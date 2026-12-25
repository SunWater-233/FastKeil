#pragma once

#include <windows.h>
#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

namespace fk::sci {

// Standard Scintilla notification code (consistent across Scintilla 1.x - 5.x)
constexpr UINT kScnAutoCSelection = 2022;

// ABI-stable prefix of Scintilla's SCNotification struct (consistent across Scintilla 1.x - 5.x)
struct ScNotificationHeader {
    NMHDR       nmhdr;
    intptr_t    position;
    int         ch;
    int         modifiers;
    int         modificationType;
    const char* text;
};
static_assert(offsetof(ScNotificationHeader, position) == sizeof(NMHDR), "SCNotification::position offset mismatch");
static_assert(offsetof(ScNotificationHeader, ch) == sizeof(NMHDR) + sizeof(intptr_t), "SCNotification::ch offset mismatch");
static_assert(offsetof(ScNotificationHeader, text) == sizeof(NMHDR) + sizeof(intptr_t) + 3 * sizeof(int), "SCNotification::text offset mismatch");

bool IsIdentChar(char c);
bool IsScintillaHwnd(HWND hwnd);
bool IsReadOnly(HWND hwnd);
bool IsCppEditor(HWND hwnd);
bool IsForbiddenCppStyle(int rawStyle);
bool HasSelection(HWND hwnd);

LRESULT GetCurrentPos(HWND hwnd);
LRESULT GetDocumentPointer(HWND hwnd);
LRESULT GetLineFromPos(HWND hwnd, LRESULT pos);
LRESULT GetPosFromLine(HWND hwnd, LRESULT line0);
int     GetStyleAt(HWND hwnd, LRESULT pos);

bool ReadLine(HWND hwnd, LRESULT line0, std::string& out);
bool ReadDocument(HWND hwnd, std::string& out, size_t maxBytes = 4 * 1024 * 1024);

// Reads the ASCII identifier immediately preceding the caret on the given Scintilla HWND.
std::string ReadTypedIdentifierAtCaret(HWND hwnd);
std::string ReadTypedIdentifierFromFocus();

// Walks parent MDI frames to read the edited tab title (without trailing '*').
std::wstring ReadWindowTitle(HWND hwnd);

// Keys are normalized full paths. Never guess between duplicate basenames.
std::wstring ResolveEditorKey(const std::wstring& title, const std::wstring& boundKey,
                              const std::vector<std::wstring>& keys);

// Auto-completion popup helpers
bool        IsAutoCActive(HWND hwnd);
void        CancelAutoC(HWND hwnd);
std::string GetAutoCSelectedWord(HWND hwnd);
char        GetAutoCSeparator(HWND hwnd);
void        ShowAutoC(HWND hwnd, size_t lenEntered, const std::string& list);

// Editor formatting settings
std::string GetIndentUnit(HWND hwnd);
const char* GetEolString(HWND hwnd);

// Atomic undoable target replacement + caret positioning
void ReplaceRangeAndSetCaret(HWND hwnd, LRESULT start, LRESULT end,
                             const std::string& text, size_t caretOffset);

} // namespace fk::sci
