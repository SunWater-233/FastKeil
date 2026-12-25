#pragma once

#include <windows.h>
#include <cstdint>
#include <functional>
#include <map>
#include <mutex>
#include <string>
#include <stop_token>
#include <string_view>
#include <unordered_set>

namespace fk {

struct ExpandedSnippet {
    std::string text;
    size_t caretOffset = 0; // byte offset inside `text` where cursor should be placed
};

struct DirectCompletionRequest {
    HWND hwnd = nullptr;
    LRESULT caretPos = 0;
    LRESULT document = 0;
    uint32_t line1 = 0;
    uint32_t col1 = 0;
    char listSeparator = ' ';
    std::string typedPrefix;
    std::string rawBuffer;
};

using DirectCompletionHandler = std::function<void(DirectCompletionRequest&&)>;
using HasActiveTuCheck = std::function<bool()>;

// Pure helper for unit testing and runtime formatting.
// Supports built-in C/C++ snippets plus optional user overrides loaded from snippets.ini.
bool ExpandCppSnippet(std::string_view keyword,
                      std::string_view baseIndent,
                      std::string_view unitIndent,
                      std::string_view eol,
                      ExpandedSnippet& out,
                      const std::map<std::string, std::string>* customTemplates = nullptr);

// Parse a snippets.ini file (lines of "trigger=template" with \n, \t, \\ escapes and '|' caret).
std::map<std::string, std::string> ParseCustomSnippetsIni(std::string_view iniContent);

// Pure helper: determine whether "()" should be appended immediately after `completedSymbol`
// ending at byte offset `caretCol` within `lineText`.
bool ShouldInsertFunctionParens(std::string_view lineText,
                                size_t caretCol,
                                std::string_view completedSymbol);

class EditorAssist {
public:
    static EditorAssist& Instance();

    void SetDirectCompletionCallbacks(HasActiveTuCheck hasTuCheck, DirectCompletionHandler handler);

    // Install thread-local WH_GETMESSAGE hook on the current (UI) thread.
    void InstallOnCurrentThread();
    void Uninstall();
    void DetachOnExit();

    // Thread-safe: called from completion worker to open Scintilla AutoC popup on the UI thread.
    void PostDirectPopup(HWND hwnd, LRESULT document, LRESULT expectedPos, std::string prefix, std::string list,
                         std::stop_token cancel);

    // Thread-safe: record callable symbol names from the latest clangd completion response.
    void UpdateCallableCompletions(HWND hwnd, std::unordered_set<std::string> symbols,
                                   std::stop_token cancel = {});

private:
    EditorAssist() = default;
    static LRESULT CALLBACK GetMsgProc(int code, WPARAM wParam, LPARAM lParam);
    static LRESULT CALLBACK CallWndRetProc(int code, WPARAM wParam, LPARAM lParam);
    static VOID CALLBACK RetriggerTimerProc(HWND hwnd, UINT msg, UINT_PTR idEvent, DWORD dwTime);

    void LoadCustomSnippets();
    bool TryHandleTabOnScintilla(HWND hwnd);
    void ArmRetriggerTimer(HWND hwnd, bool fromDelete);
    void CancelRetriggerTimer();
    void OnRetriggerTimer(HWND hwnd);
    void HandleShowDirectPopup(HWND hwnd);
    void OnScnAutoCSelection(const NMHDR* nm);
    void HandlePostAutoC(HWND hwnd);
    bool IsCallableCompletion(HWND hwnd, std::string_view symbol);

    HHOOK hook_ = nullptr;
    HHOOK callWndRetHook_ = nullptr;
    HANDLE ownedSnippetGuard_ = nullptr;
    DWORD hookThreadId_ = 0;
    UINT showPopupMsg_ = 0;
    UINT postAutoCMsg_ = 0;
    UINT_PTR retriggerTimerId_ = 0;

    HWND pendingTimerHwnd_ = nullptr;
    bool pendingTimerFromDelete_ = false;

    HasActiveTuCheck hasTuCheck_;
    DirectCompletionHandler directHandler_;
    std::map<std::string, std::string> customSnippets_;

    struct PendingPopup {
        HWND hwnd = nullptr;
        LRESULT expectedPos = 0;
        LRESULT document = 0;
        std::string prefix;
        std::stop_token cancel;
        std::string list;
    };
    std::mutex popupMu_;
    PendingPopup pendingPopup_;

    std::mutex callableMu_;
    struct Callables {
        std::unordered_set<std::string> symbols;
        std::stop_token cancel;
        bool Contains(const std::string& word) const {
            return !cancel.stop_requested() && symbols.contains(word);
        }
    };
    std::map<HWND, Callables> callableByHwnd_;
    Callables fallbackCallables_;
    HWND lastCallableHwnd_ = nullptr;

    struct PendingPostAutoC {
        HWND hwnd = nullptr;
        std::string symbol;
    };
    std::mutex postAutoCMu_;
    PendingPostAutoC pendingPostAutoC_;
};

} // namespace fk
