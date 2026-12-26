#include "snippets.h"

#include "config.h"
#include "encoding.h"
#include "mini_json.h"
#include "scintilla_bridge.h"

#include <algorithm>
#include <cstdio>
#include <iterator>

namespace fk {
namespace {

constexpr DWORD kMaxSnippetBytes = 1024 * 1024;

bool ValidTrigger(std::string_view key) {
    return !key.empty() && std::all_of(key.begin(), key.end(), sci::IsIdentChar);
}

std::string_view StripBom(std::string_view text) {
    if (text.starts_with("\xEF\xBB\xBF")) text.remove_prefix(3);
    return text;
}

bool AppendVariable(std::string_view name, std::string_view fileName,
                    const SYSTEMTIME& now, std::string& out) {
    if (name == "TM_FILENAME") {
        out += fileName;
    } else if (name == "TM_FILENAME_BASE" || name == "TM_FILENAME_BASE:/upcase") {
        auto base = fileName.substr(0, fileName.rfind('.'));
        if (name.ends_with(":/upcase")) {
            auto wide = Utf8ToWide(base);
            CharUpperBuffW(wide.data(), static_cast<DWORD>(wide.size()));
            out += WideToUtf8(wide);
        } else out += base;
    } else if (name == "USER") {
        wchar_t user[257]{};
        DWORD count = static_cast<DWORD>(std::size(user));
        if (!GetUserNameW(user, &count)) return false;
        out += WideToUtf8(user);
    } else {
        int value;
        if (name == "CURRENT_YEAR") value = now.wYear;
        else if (name == "CURRENT_MONTH") value = now.wMonth;
        else if (name == "CURRENT_DATE") value = now.wDay;
        else return false;
        char digits[12];
        std::snprintf(digits, sizeof(digits), "%02d", value);
        out += digits;
    }
    return true;
}

bool RenderTemplate(std::string_view tmpl, std::string_view baseIndent, std::string_view unitIndent,
                    std::string_view eol, std::string_view fileName, ExpandedSnippet& out) {
    out.text.clear();
    out.text.reserve(tmpl.size());
    out.caretOffset = std::string::npos;
    SYSTEMTIME now{};
    GetLocalTime(&now);
    // JSON has already decoded the strings. Never reinterpret backslashes or C operators.
    for (size_t i = 0; i < tmpl.size(); ++i) {
        const char c = tmpl[i];
        if (c == '\n') {
            out.text.append(eol);
            out.text.append(baseIndent);
        } else if (c == '\t') {
            out.text.append(unitIndent);
        } else if (c == '$' && tmpl.substr(i, 2) == "$0") {
            if (out.caretOffset == std::string::npos) out.caretOffset = out.text.size();
            ++i;
        } else if (c == '$' && tmpl.substr(i, 2) == "${") {
            const auto end = tmpl.substr(i, 40).find('}');
            if (end != std::string_view::npos &&
                AppendVariable(tmpl.substr(i + 2, end - 2), fileName, now, out.text)) {
                i += end;
            } else out.text += c;
        } else {
            out.text += c;
        }
        if (out.text.size() > kMaxSnippetBytes) return false;
    }
    if (out.caretOffset == std::string::npos) out.caretOffset = out.text.size();
    return true;
}

} // namespace

bool ParseSnippetsJson(std::string_view content, SnippetTemplates& templates) {
    JsonValue root;
    if (!IsValidUtf8(content) || !JsonValue::Parse(StripBom(content), root) || !root.IsObject()) return false;
    SnippetTemplates parsed;
    size_t bytes = 0;
    for (const auto& [name, snippet] : root.objVal) {
        const auto* prefix = snippet.Get("prefix");
        const auto* body = snippet.Get("body");
        if (!prefix || !body) return false;

        std::string text;
        if (body->IsArray()) {
            // Optional visual indent width. Without it, keep every space verbatim.
            size_t indentSize = 0;
            if (const auto* size = snippet.Get("indentSize")) {
                if (size->type != JsonValue::Type::Int || size->intVal <= 0 || size->intVal > 256) return false;
                indentSize = static_cast<size_t>(size->intVal);
            }
            for (size_t i = 0; i < body->arrVal.size(); ++i) {
                const auto& row = body->arrVal[i];
                if (!row.IsString()) return false;
                if (i) text += '\n';
                std::string_view line = row.AsString();
                if (indentSize) {
                    const auto spaces = std::min(line.find_first_not_of(' '), line.size());
                    text.append(spaces / indentSize, '\t');
                    line.remove_prefix(spaces - spaces % indentSize);
                }
                text += line;
            }
        } else if (body->IsString()) text = body->AsString();
        if (text.empty() || text.find('\0') != text.npos) return false;

        auto add = [&](const JsonValue& key) {
            if (!ValidTrigger(key.AsString())) return false;
            // A long list of aliases must not multiply a large template without bound.
            bytes += text.size();
            if (bytes > kMaxSnippetBytes) return false;
            parsed[key.AsString()] = text;
            return true;
        };
        if (prefix->IsArray()) {
            if (prefix->arrVal.empty() || !std::all_of(prefix->arrVal.begin(), prefix->arrVal.end(), add)) return false;
        } else if (!add(*prefix)) return false;
    }
    templates = std::move(parsed);
    return true;
}

bool ExpandCppSnippet(std::string_view keyword, std::string_view baseIndent,
                      std::string_view unitIndent, std::string_view eol, ExpandedSnippet& out,
                      const SnippetTemplates& templates, std::string_view fileName) {
    const auto it = templates.find(std::string(keyword));
    return it != templates.end() && RenderTemplate(it->second, baseIndent, unitIndent, eol, fileName, out);
}

void SnippetStore::Initialize(const std::wstring& dataDir) {
    if (dataDir.empty()) return;
    std::lock_guard lock(mu_);
    path_ = dataDir + L"\\snippets.json";
    RefreshLocked();
}

std::unordered_set<std::string> SnippetStore::Candidates(std::string_view prefix) {
    std::unordered_set<std::string> candidates;
    std::lock_guard lock(mu_);
    RefreshLocked();
    for (auto it = templates_.lower_bound(std::string(prefix));
         it != templates_.end() && it->first.starts_with(prefix); ++it) {
        candidates.insert(it->first);
    }
    return candidates;
}

void SnippetStore::RefreshLocked() {
    if (path_.empty()) return;
    WIN32_FILE_ATTRIBUTE_DATA info{};
    if (!GetFileAttributesExW(path_.c_str(), GetFileExInfoStandard, &info)) {
        const DWORD error = GetLastError();
        if (error == ERROR_FILE_NOT_FOUND || error == ERROR_PATH_NOT_FOUND) {
            templates_.clear();
            file_ = {};
        }
        return;
    }
    if (file_.dwFileAttributes && info.nFileSizeLow == file_.nFileSizeLow &&
        info.nFileSizeHigh == file_.nFileSizeHigh &&
        CompareFileTime(&info.ftLastWriteTime, &file_.ftLastWriteTime) == 0) return;

    if (info.nFileSizeHigh || info.nFileSizeLow > kMaxSnippetBytes) {
        LogMsg(1, "Ignoring snippets.json larger than 1 MiB");
        file_ = info;
        return;
    }

    // Keep the previous templates during a save. Retry on the next completion or Tab.
    HANDLE h = CreateFileW(path_.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_DELETE,
                           nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (h == INVALID_HANDLE_VALUE) return;
    std::string content(info.nFileSizeLow + 1, '\0');
    DWORD read = 0;
    BOOL ok = ReadFile(h, content.data(), static_cast<DWORD>(content.size()), &read, nullptr);
    CloseHandle(h);
    if (!ok || read != info.nFileSizeLow) return;
    content.resize(read);
    file_ = info;
    if (!ParseSnippetsJson(content, templates_)) {
        LogMsg(1, "Invalid snippets.json: expected UTF-8 JSON with prefix and body. Keeping last valid snippets");
        return;
    }
    LogMsg(1, "Loaded %zu snippet(s) from snippets.json", templates_.size());
}

bool SnippetStore::Expand(std::string_view typed, std::string_view selected,
                          std::string_view baseIndent, std::string_view unitIndent,
                          std::string_view eol, std::string_view fileName, ExpandedSnippet& out) {
    std::lock_guard lock(mu_);
    RefreshLocked();
    if (ExpandCppSnippet(selected, baseIndent, unitIndent, eol, out, templates_, fileName)) return true;
    // A non-snippet completion must not hide an exact trigger.
    return typed != selected &&
           ExpandCppSnippet(typed, baseIndent, unitIndent, eol, out, templates_, fileName);
}

} // namespace fk
