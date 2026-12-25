#pragma once

#include <windows.h>
#include <cstdint>
#include <functional>
#include <map>
#include <mutex>
#include <string>
#include <string_view>

namespace fk {

struct ExpandedSnippet {
    std::string text;
    size_t caretOffset = 0; // byte offset inside `text` where cursor should be placed
};

struct DirectCompletionRequest {
    HWND hwnd = nullptr;
    LRESULT caretPos = 0;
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

class EditorAssist {
public:
    static EditorAssist& Instance();

    void SetDirectCompletionCallbacks(HasActiveTuCheck hasTuCheck, DirectCompletionHandler handler);

    // Install thread-local WH_GETMESSAGE hook on the current (UI) thread.
    void InstallOnCurrentThread();
    void Uninstall();
    void DetachOnExit();

    // Thread-safe: called from completion worker to open Scintilla AutoC popup on the UI thread.
    void PostDirectPopup(HWND hwnd, LRESULT expectedPos, size_t wordLen, std::string list);

private:
    EditorAssist() = default;
    static LRESULT CALLBACK GetMsgProc(int code, WPARAM wParam, LPARAM lParam);
    static VOID CALLBACK RetriggerTimerProc(HWND hwnd, UINT msg, UINT_PTR idEvent, DWORD dwTime);

    void LoadCustomSnippets();
    bool TryHandleTabOnScintilla(HWND hwnd);
    void ArmRetriggerTimer(HWND hwnd, bool fromDelete);
    void CancelRetriggerTimer();
    void OnRetriggerTimer(HWND hwnd);
    void HandleShowDirectPopup(HWND hwnd);

    HHOOK hook_ = nullptr;
    HANDLE ownedSnippetGuard_ = nullptr;
    DWORD hookThreadId_ = 0;
    UINT showPopupMsg_ = 0;
    UINT_PTR retriggerTimerId_ = 0;

    HWND pendingTimerHwnd_ = nullptr;
    bool pendingTimerFromDelete_ = false;

    HasActiveTuCheck hasTuCheck_;
    DirectCompletionHandler directHandler_;
    std::map<std::string, std::string> customSnippets_;

    struct PendingPopup {
        HWND hwnd = nullptr;
        LRESULT expectedPos = 0;
        size_t wordLen = 0;
        std::string list;
    };
    std::mutex popupMu_;
    PendingPopup pendingPopup_;
};

} // namespace fk
