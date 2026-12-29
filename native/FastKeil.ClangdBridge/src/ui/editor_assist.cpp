#include "editor_assist.h"

#include "config.h"
#include "encoding.h"
#include "scintilla_bridge.h"

#include <cctype>
#include <cstring>

namespace fk {

namespace {

constexpr UINT kRetriggerDebounceMs = 110;

std::string_view TrimWs(std::string_view s) {
    while (!s.empty() && (s.front() == ' ' || s.front() == '\t' || s.front() == '\r' || s.front() == '\n')) s.remove_prefix(1);
    while (!s.empty() && (s.back() == ' ' || s.back() == '\t' || s.back() == '\r' || s.back() == '\n')) s.remove_suffix(1);
    return s;
}

// Only offer triggers in positions where Tab can actually replace the identifier.
std::string_view SnippetPrefix(std::string_view line, size_t col) {
    if (col == 0 || col > line.size() || !TrimWs(line.substr(col)).empty()) return {};
    size_t start = col;
    while (start && sci::IsIdentChar(line[start - 1])) --start;
    auto before = TrimWs(line.substr(0, start));
    if (before.starts_with('#') || before.ends_with('.') || before.ends_with('>') ||
        before.ends_with(':') || before.ends_with('#')) return {};
    return line.substr(start, col - start);
}

} // namespace

bool ShouldInsertFunctionParens(std::string_view lineText,
                                size_t caretCol,
                                std::string_view completedSymbol) {
    if (completedSymbol.empty() || caretCol < completedSymbol.size() || caretCol > lineText.size()) {
        return false;
    }

    size_t indentEnd = 0;
    while (indentEnd < lineText.size() && (lineText[indentEnd] == ' ' || lineText[indentEnd] == '\t')) {
        ++indentEnd;
    }
    if (indentEnd < lineText.size() && lineText[indentEnd] == '#') {
        return false;
    }

    size_t wordStart = caretCol - completedSymbol.size();
    if (lineText.compare(wordStart, completedSymbol.size(), completedSymbol) != 0) {
        return false;
    }
    if (wordStart > 0 && sci::IsIdentChar(lineText[wordStart - 1])) {
        return false;
    }
    if (caretCol < lineText.size() && sci::IsIdentChar(lineText[caretCol])) {
        return false;
    }

    size_t next = caretCol;
    while (next < lineText.size() && (lineText[next] == ' ' || lineText[next] == '\t')) {
        ++next;
    }
    if (next < lineText.size() && lineText[next] == '(') {
        return false;
    }
    return true;
}

EditorAssist& EditorAssist::Instance() {
    static EditorAssist inst;
    return inst;
}

void EditorAssist::SetDirectCompletionCallbacks(HasActiveTuCheck hasTuCheck, DirectCompletionHandler handler) {
    hasTuCheck_ = std::move(hasTuCheck);
    directHandler_ = std::move(handler);
}

std::unordered_set<std::string> EditorAssist::SnippetCandidates(std::string_view line, size_t caretCol) {
    const auto prefix = SnippetPrefix(line, caretCol);
    if (prefix.empty() || !ConfigManager::Instance().Config().snippetsEnabled) return {};

    return snippets_.Candidates(prefix);
}

void EditorAssist::InstallOnCurrentThread() {
    if (hook_ != nullptr) return;
    const auto& cfg = ConfigManager::Instance().Config();
    if (!cfg.snippetsEnabled && !cfg.autoRetriggerCompletion && !cfg.autoFunctionParens) return;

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
        // Both AC5 and AC6 publish candidates even though only one DLL handles Tab.
        snippets_.Initialize(cfg.dataDir);
    }

    showPopupMsg_ = RegisterWindowMessageW(cfg.isUvClang ? L"FastKeil_ShowAutoC_AC6_v1"
                                                        : L"FastKeil_ShowAutoC_AC5_v1");
    postAutoCMsg_ = RegisterWindowMessageW(cfg.isUvClang ? L"FastKeil_PostAutoC_AC6_v1"
                                                         : L"FastKeil_PostAutoC_AC5_v1");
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

    if (cfg.autoFunctionParens) {
        callWndRetHook_ = SetWindowsHookExW(WH_CALLWNDPROCRET, &EditorAssist::CallWndRetProc, nullptr, tid);
        if (!callWndRetHook_) {
            LogMsg(1, "EditorAssist: SetWindowsHookExW(WH_CALLWNDPROCRET) failed (%lu)",
                   static_cast<unsigned long>(GetLastError()));
        }
    }

    LogMsg(1, "UI hook installed on thread %lu (snippets=%d retrigger=%d funcParens=%d)",
           static_cast<unsigned long>(tid),
           ownedSnippetGuard_ != nullptr ? 1 : 0,
           cfg.autoRetriggerCompletion ? 1 : 0,
           callWndRetHook_ != nullptr ? 1 : 0);
}

void EditorAssist::Uninstall() {
    CancelRetriggerTimer();
    {
        std::scoped_lock lock(popupMu_, postAutoCMu_, callableMu_);
        pendingPopup_ = {};
        pendingPostAutoC_ = {};
        callableByHwnd_.clear();
        fallbackCallables_ = {};
        lastCallableHwnd_ = nullptr;
    }
    if (callWndRetHook_) {
        UnhookWindowsHookEx(callWndRetHook_);
        callWndRetHook_ = nullptr;
    }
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
    if (callWndRetHook_) {
        UnhookWindowsHookEx(callWndRetHook_);
        callWndRetHook_ = nullptr;
    }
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

void EditorAssist::PostDirectPopup(HWND hwnd, LRESULT document, LRESULT expectedPos,
                                   std::string prefix, std::string list, std::stop_token cancel) {
    if (!hwnd || list.empty() || showPopupMsg_ == 0) return;
    {
        std::lock_guard<std::mutex> lk(popupMu_);
        pendingPopup_.hwnd = hwnd;
        pendingPopup_.expectedPos = expectedPos;
        pendingPopup_.document = document;
        pendingPopup_.prefix = std::move(prefix);
        pendingPopup_.cancel = cancel;
        pendingPopup_.list = std::move(list);
    }
    if (!PostMessageA(hwnd, showPopupMsg_, 0, 0)) {
        std::lock_guard lock(popupMu_);
        if (pendingPopup_.cancel == cancel) pendingPopup_ = {};
    }
}

void EditorAssist::UpdateCallableCompletions(HWND hwnd, std::unordered_set<std::string> symbols,
                                             std::stop_token cancel) {
    std::lock_guard<std::mutex> lk(callableMu_);
    if (hwnd) {
        callableByHwnd_[hwnd] = {std::move(symbols), cancel};
        lastCallableHwnd_ = hwnd;
        if (callableByHwnd_.size() > 32) {
            for (auto it = callableByHwnd_.begin(); it != callableByHwnd_.end(); ) {
                if (!IsWindow(it->first)) it = callableByHwnd_.erase(it);
                else ++it;
            }
        }
    } else {
        fallbackCallables_ = {std::move(symbols), cancel};
        lastCallableHwnd_ = nullptr;
    }
}

bool EditorAssist::IsCallableCompletion(HWND hwnd, std::string_view symbol) {
    std::lock_guard<std::mutex> lk(callableMu_);
    std::string key(symbol);
    if (hwnd) {
        if (auto it = callableByHwnd_.find(hwnd); it != callableByHwnd_.end()) {
            if (it->second.Contains(key)) return true;
        }
    }
    if (lastCallableHwnd_ == nullptr) {
        return fallbackCallables_.Contains(key);
    }
    return false;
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
    // KillTimer cannot retract an already queued WM_TIMER. Never put a
    // pointer into this DLL in a message that might outlive Uninstall().
    if (!SetTimer(hwnd, retriggerTimerId_, kRetriggerDebounceMs, nullptr))
        pendingTimerHwnd_ = nullptr;
}

void EditorAssist::CancelRetriggerTimer() {
    if (pendingTimerHwnd_) {
        KillTimer(pendingTimerHwnd_, retriggerTimerId_);
        pendingTimerHwnd_ = nullptr;
        pendingTimerFromDelete_ = false;
    }
}

void EditorAssist::OnRetriggerTimer(HWND hwnd) {
    bool fromDelete = pendingTimerFromDelete_;
    CancelRetriggerTimer();

    if (!directHandler_ || !hasTuCheck_ || !hasTuCheck_()) return;
    if (GetFocus() != hwnd) return;
    if (!sci::IsScintillaHwnd(hwnd) || sci::IsReadOnly(hwnd) || !sci::IsCppEditor(hwnd)) return;
    if (sci::HasSelection(hwnd)) return;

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
    if (wordLen == 0) return;

    std::string typedPrefix = lineText.substr(wordStart, wordLen);
    if (std::isdigit(static_cast<unsigned char>(typedPrefix[0]))) return;
    if (wordStart > 0 && lineText[wordStart - 1] == '#') return;

    if (sci::IsForbiddenCppStyle(sci::GetStyleAt(hwnd, lineStart + static_cast<LRESULT>(wordStart)))) return;

    // An open popup may still contain results for an earlier, shorter prefix.
    // Preserve a matching selection, but let clangd retry an unmatched prefix.
    if (!fromDelete && sci::IsAutoCActive(hwnd)) {
        const auto selected = sci::GetAutoCSelectedWord(hwnd);
        if (_strnicmp(selected.c_str(), typedPrefix.c_str(), wordLen) == 0) return;
    }
    if (wordLen < 3 && SnippetCandidates(lineText, col).empty()) return;

    std::string fullBuf;
    if (!sci::ReadDocument(hwnd, fullBuf) || fullBuf.empty()) return;

    DirectCompletionRequest req;
    req.hwnd = hwnd;
    req.caretPos = pos;
    req.document = sci::GetDocumentPointer(hwnd);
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
    if (sci::GetDocumentPointer(hwnd) != popup.document || sci::GetCurrentPos(hwnd) != popup.expectedPos) return;

    if (popup.cancel.stop_requested() || sci::ReadTypedIdentifierAtCaret(hwnd) != popup.prefix) return;
    sci::ShowAutoC(popup.hwnd, popup.prefix.size(), popup.list);
}

LRESULT CALLBACK EditorAssist::CallWndRetProc(int code, WPARAM wParam, LPARAM lParam) {
    auto& self = Instance();
    if (code == HC_ACTION && lParam != 0) {
        const auto* ret = reinterpret_cast<const CWPRETSTRUCT*>(lParam);
        if (ret->message == WM_NOTIFY && ret->lParam != 0) {
            const auto* nm = reinterpret_cast<const NMHDR*>(ret->lParam);
            if (nm->code == sci::kScnAutoCSelection) {
                self.OnScnAutoCSelection(nm);
            }
        }
    }
    return CallNextHookEx(self.callWndRetHook_, code, wParam, lParam);
}

void EditorAssist::OnScnAutoCSelection(const NMHDR* nm) {
    if (!nm || postAutoCMsg_ == 0) return;
    if (!ConfigManager::Instance().Config().autoFunctionParens) return;

    const auto* scn = reinterpret_cast<const sci::ScNotificationHeader*>(nm);
    // Skip printable fill-up characters (e.g. '(', ';', ',', '.') so we never double-insert parens
    // or append () when taking a function pointer followed by ',' / ';'.
    if (scn->ch != 0 && scn->ch != '\r' && scn->ch != '\n' && scn->ch != '\t') return;
    if (!scn->text || !*scn->text) return;

    HWND hwnd = nm->hwndFrom;
    if (!sci::IsScintillaHwnd(hwnd)) return;

    std::string_view raw(scn->text);
    size_t cut = raw.find_first_of("? \t\r\n(");
    if (cut != std::string_view::npos) raw = raw.substr(0, cut);
    if (raw.empty()) return;

    bool callable = IsCallableCompletion(hwnd, raw);
    LogMsg(2, "SCN_AUTOCSELECTION symbol='%.*s' ch=%d callable=%d",
           static_cast<int>(raw.size()), raw.data(), scn->ch, callable ? 1 : 0);
    if (!callable) return;

    {
        std::lock_guard<std::mutex> lk(postAutoCMu_);
        pendingPostAutoC_.hwnd = hwnd;
        pendingPostAutoC_.symbol.assign(raw);
    }
    PostMessageA(hwnd, postAutoCMsg_, 0, 0);
}

void EditorAssist::HandlePostAutoC(HWND hwnd) {
    PendingPostAutoC pending;
    {
        std::lock_guard<std::mutex> lk(postAutoCMu_);
        if (pendingPostAutoC_.hwnd != hwnd || pendingPostAutoC_.symbol.empty()) return;
        pending = std::move(pendingPostAutoC_);
        pendingPostAutoC_ = {};
    }

    CancelRetriggerTimer();

    if (!sci::IsScintillaHwnd(pending.hwnd) || sci::IsReadOnly(pending.hwnd) || !sci::IsCppEditor(pending.hwnd)) return;
    if (sci::HasSelection(pending.hwnd) || sci::IsAutoCActive(pending.hwnd)) return;

    LRESULT pos = sci::GetCurrentPos(pending.hwnd);
    if (pos <= 0) return;
    LRESULT line0 = sci::GetLineFromPos(pending.hwnd, pos);
    LRESULT lineStart = sci::GetPosFromLine(pending.hwnd, line0);
    if (lineStart < 0 || pos < lineStart) return;

    std::string lineText;
    if (!sci::ReadLine(pending.hwnd, line0, lineText)) return;

    size_t col = static_cast<size_t>(pos - lineStart);
    if (!IsCallableCompletion(hwnd, pending.symbol) || !ShouldInsertFunctionParens(lineText, col, pending.symbol)) return;

    LRESULT wordStartPos = pos - static_cast<LRESULT>(pending.symbol.size());
    if (sci::IsForbiddenCppStyle(sci::GetStyleAt(pending.hwnd, wordStartPos))) return;

    sci::ReplaceRangeAndSetCaret(pending.hwnd, pos, pos, "()", 1);
    LogMsg(2, "Inserted '()' for function completion '%s'", pending.symbol.c_str());
}

LRESULT CALLBACK EditorAssist::GetMsgProc(int code, WPARAM wParam, LPARAM lParam) {
    auto& self = Instance();
    if (code == HC_ACTION && wParam == PM_REMOVE && lParam != 0) {
        MSG* msg = reinterpret_cast<MSG*>(lParam);

        if (msg->message == WM_TIMER && msg->wParam == self.retriggerTimerId_ &&
            msg->hwnd && msg->hwnd == self.pendingTimerHwnd_) {
            self.OnRetriggerTimer(msg->hwnd);
            msg->message = WM_NULL;
            msg->wParam = 0;
            msg->lParam = 0;
        } else if (self.showPopupMsg_ != 0 && msg->message == self.showPopupMsg_) {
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
        } else if (self.postAutoCMsg_ != 0 && msg->message == self.postAutoCMsg_) {
            bool mine = false;
            {
                std::lock_guard<std::mutex> lk(self.postAutoCMu_);
                mine = (self.pendingPostAutoC_.hwnd == msg->hwnd && !self.pendingPostAutoC_.symbol.empty());
            }
            if (mine) {
                self.HandlePostAutoC(msg->hwnd);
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
    std::string typedWord(SnippetPrefix(lineText, col));
    if (typedWord.empty()) return false;
    size_t wordStart = col - typedWord.size();

    if (sci::IsForbiddenCppStyle(sci::GetStyleAt(hwnd, lineStart + static_cast<LRESULT>(wordStart)))) return false;

    bool autoCActive = sci::IsAutoCActive(hwnd);
    std::string targetKeyword = autoCActive ? sci::GetAutoCSelectedWord(hwnd) : typedWord;
    if (!targetKeyword.starts_with(typedWord)) targetKeyword = typedWord;

    std::string unitIndent = sci::GetIndentUnit(hwnd);
    const char* eol = sci::GetEolString(hwnd);
    std::string_view baseIndent(lineText.data(), lineText.find_first_not_of(" \t"));

    const auto title = sci::ReadWindowTitle(hwnd);
    const auto fileName = WideToUtf8(title.substr(title.find_last_of(L"\\/") + 1));
    ExpandedSnippet expanded;
    if (!snippets_.Expand(typedWord, targetKeyword, baseIndent, unitIndent, eol, fileName, expanded)) return false;

    if (autoCActive) sci::CancelAutoC(hwnd);

    LRESULT replaceStart = lineStart + static_cast<LRESULT>(wordStart);
    sci::ReplaceRangeAndSetCaret(hwnd, replaceStart, pos, expanded.text, expanded.caretOffset);

    LogMsg(2, "Expanded snippet for '%s'", typedWord.c_str());
    return true;
}

} // namespace fk
