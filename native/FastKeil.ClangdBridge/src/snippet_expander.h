#pragma once

#include <windows.h>
#include <string>
#include <string_view>

namespace fk {

struct ExpandedSnippet {
    std::string text;
    size_t caretOffset = 0; // byte offset inside `text` where cursor should be placed
};

// Pure helper for unit testing and runtime formatting:
// Given a snippet trigger keyword (e.g. "if", "while", "switch", "for"),
// current line leading indent, one level indent unit, and EOL string,
// returns true and fills `out` if the keyword has a snippet template.
bool ExpandCppSnippet(std::string_view keyword,
                      std::string_view baseIndent,
                      std::string_view unitIndent,
                      std::string_view eol,
                      ExpandedSnippet& out);

class SnippetExpander {
public:
    static SnippetExpander& Instance();

    // Install thread-local WH_GETMESSAGE hook on the current (UI) thread.
    // Uses a process-local named mutex so only one DLL instance (UVAC or UvClang) installs the hook.
    void InstallOnCurrentThread();

    // Uninstall hook cleanly (must be called on the same thread, e.g. from InitDll(2)).
    void Uninstall();

    // Non-blocking emergency teardown on DLL unload.
    void DetachOnExit();

private:
    SnippetExpander() = default;
    static LRESULT CALLBACK GetMsgProc(int code, WPARAM wParam, LPARAM lParam);
    bool TryHandleTabOnScintilla(HWND hwnd);

    HHOOK hook_ = nullptr;
    HANDLE ownedMutex_ = nullptr;
    DWORD hookThreadId_ = 0;
};

} // namespace fk
