#pragma once

#include <windows.h>
#include <cstdint>
#include <functional>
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

// Pure helper for unit testing and runtime formatting:
bool ExpandCppSnippet(std::string_view keyword,
                      std::string_view baseIndent,
                      std::string_view unitIndent,
                      std::string_view eol,
                      ExpandedSnippet& out);

// Must be called on the UI thread (e.g. inside GetCodeCompletion).
// If the focused window is a Keil Scintilla editor, returns the ASCII identifier
// immediately preceding the caret (e.g. "HAL" or "HAL_G"); otherwise returns "".
std::string ReadTypedIdentifierFromFocusScintilla();

// Returns true if hwnd is a Scintilla editor control.
bool IsScintillaHwnd(HWND hwnd);

// Attempts to extract the edited filename/title from the Scintilla control's parent MDI window.
std::wstring ReadScintillaWindowTitle(HWND hwnd);

class SnippetExpander {
public:
    static SnippetExpander& Instance();

    void SetDirectCompletionCallbacks(HasActiveTuCheck hasTuCheck, DirectCompletionHandler handler);

    // Install thread-local WH_GETMESSAGE hook on the current (UI) thread.
    // Tab snippet expansion is guarded so only one DLL instance owns it per process,
    // while smart auto-retrigger runs on whichever DLL instance owns the active project's TUs.
    void InstallOnCurrentThread();

    // Uninstall hook cleanly (must be called on the same thread, e.g. from InitDll(2)).
    void Uninstall();

    // Non-blocking emergency teardown on DLL unload.
    void DetachOnExit();

    // Thread-safe: called from worker thread to show Scintilla AutoC popup on the UI thread.
    void PostDirectPopup(HWND hwnd, LRESULT expectedPos, size_t wordLen, std::string list);

private:
    SnippetExpander() = default;
    static LRESULT CALLBACK GetMsgProc(int code, WPARAM wParam, LPARAM lParam);
    static VOID CALLBACK RetriggerTimerProc(HWND hwnd, UINT msg, UINT_PTR idEvent, DWORD dwTime);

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
