#pragma once

#include <windows.h>
#include <map>
#include <mutex>
#include <string>
#include <string_view>
#include <unordered_set>

namespace fk {

struct ExpandedSnippet {
    std::string text;
    size_t caretOffset = 0; // Scintilla positions are byte offsets.
};

using SnippetTemplates = std::map<std::string, std::string>;

// On malformed JSON, leave the previous templates intact.
bool ParseSnippetsJson(std::string_view content, SnippetTemplates& templates);
bool ExpandCppSnippet(std::string_view keyword, std::string_view baseIndent,
                      std::string_view unitIndent, std::string_view eol, ExpandedSnippet& out,
                      const SnippetTemplates& templates,
                      std::string_view fileName = {});

// Shared by the UI's Tab hook and the completion worker.
class SnippetStore {
public:
    void Initialize(const std::wstring& dataDir);
    std::unordered_set<std::string> Candidates(std::string_view prefix);
    bool Expand(std::string_view typed, std::string_view selected, std::string_view baseIndent,
                std::string_view unitIndent, std::string_view eol, std::string_view fileName,
                ExpandedSnippet& out);

private:
    void RefreshLocked();
    std::mutex mu_;
    std::wstring path_;
    WIN32_FILE_ATTRIBUTE_DATA file_{};
    SnippetTemplates templates_;
};

} // namespace fk
