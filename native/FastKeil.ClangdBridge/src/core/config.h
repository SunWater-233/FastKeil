#pragma once

#include <windows.h>
#include <cstdint>
#include <map>
#include <mutex>
#include <set>
#include <string>
#include <string_view>
#include <vector>

namespace fk {

struct BridgeConfig {
    std::wstring clangdPath;
    std::wstring dataDir;       // %LOCALAPPDATA%\FastKeil
    std::wstring dllDir;        // Directory of loaded UVAC.dll / UvClang.dll
    std::wstring uv4Dir;        // Directory of UV4.exe
    std::wstring logPath;       // %LOCALAPPDATA%\FastKeil\clangd-bridge.log
    std::wstring compatHeader;  // %LOCALAPPDATA%\FastKeil\fastkeil_armcc_compat.h
    std::wstring armccIntrPath; // UV4\armcc_intr.h (if present)
    bool isUvClang = false;           // true if loaded as UvClang.dll (AC6)
    bool snippetsEnabled = true;      // C/C++ Tab snippet expansion (if/for/while/switch/...)
    bool autoRetriggerCompletion = true; // Auto-retrigger completion after Backspace / >3-char edits
    bool autoFunctionParens = true;   // Auto-append () and place caret inside after function completion
    int logLevel = 1;                 // 0=off, 1=info, 2=debug
    std::string abiProfile = "auto";  // "auto", "v543", or "unsupported" (overridden by FASTKEIL_KEIL_ABI)
    std::vector<std::string> extraUserFlags;
};

void LogMsg(int level, const char* fmt, ...);

class ConfigManager {
public:
    static ConfigManager& Instance();

    void Initialize(HMODULE selfModule);
    const BridgeConfig& Config() const { return cfg_; }

    // Parse Keil's 4-hex-digit length-prefixed packed list (defines/includePaths/preIncludes)
    static std::vector<std::string> ParsePackedHexList(const char* packed, bool stripQuotesAfterEq);

    // Parse AC6 whitespace-separated compiler flags (supporting quotes and @response_file)
    static std::vector<std::string> ParseExtraFlags(const char* extraFlags);

    // Check if a diagnostic in fileName at line1 should be suppressed per UVCC.ini
    bool ShouldIgnoreDiagnostic(std::string_view fileNameUtf8, uint32_t line1) const;

    // Build clangd command-line arguments (UTF-8) for a file
    std::vector<std::string> BuildClangdArgs(
        const std::wstring& filePathW,
        const std::wstring& prjPathW,
        uint32_t compilerFlags,
        const char* defines,
        const char* includePaths,
        const char* preIncludes,
        const char* extraFlags) const;

    // Update or create compile_commands.json for the project/workspace and return its directory (wide)
    std::wstring EnsureCompileCommandsDir(
        const std::wstring& prjPathW,
        const std::wstring& filePathW,
        const std::vector<std::string>& argsUtf8,
        bool& changed);

    void CloseProject(const std::wstring& prjPathW);
    void ClearProjects();

    // Register extra project source files (from openPrj/populatePrj)
    void RegisterProjectFiles(const std::wstring& prjPathW, const std::vector<std::wstring>& filesW);

private:
    ConfigManager() = default;
    void LoadIniSettings();
    void LoadUvccIgnoreRules();
    void EnsureArmccCompatHeader();
    std::wstring DiscoverClangd();

    BridgeConfig cfg_;
    bool initialized_ = false;
    // lowercased basename -> set of ignored lines (0 means '*' = ignore all lines)
    std::map<std::string, std::set<uint32_t>> uvccIgnore_;

    mutable std::mutex cdbMu_;
    // projectKey -> (fileKey -> {filePathUtf8, directoryUtf8, argsUtf8})
    struct CdbEntry {
        std::string fileUtf8;
        std::string dirUtf8;
        std::vector<std::string> argsUtf8;
        uint64_t hash = 0;
    };
    std::map<std::wstring, std::map<std::wstring, CdbEntry>> cdbByPrj_;
    std::map<std::wstring, std::vector<std::wstring>> prjFiles_;
};

} // namespace fk
