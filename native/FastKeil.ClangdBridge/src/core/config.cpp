#include "config.h"

#include "encoding.h"
#include "mini_json.h"

#include <windows.h>
#include <algorithm>
#include <cstdarg>
#include <cstdio>
#include <fstream>
#include <mutex>

namespace fk {

namespace {

std::mutex g_logMu;
int g_logLevel = 1;
std::wstring g_logPath;

bool FileExistsW(const std::wstring& p) {
    DWORD attr = GetFileAttributesW(p.c_str());
    return attr != INVALID_FILE_ATTRIBUTES && !(attr & FILE_ATTRIBUTE_DIRECTORY);
}

bool DirExistsW(const std::wstring& p) {
    DWORD attr = GetFileAttributesW(p.c_str());
    return attr != INVALID_FILE_ATTRIBUTES && (attr & FILE_ATTRIBUTE_DIRECTORY);
}

void EnsureDirRecursiveW(const std::wstring& dir) {
    if (dir.empty() || DirExistsW(dir)) return;
    size_t slash = dir.find_last_of(L"\\/");
    if (slash != std::wstring::npos && slash > 2) {
        EnsureDirRecursiveW(dir.substr(0, slash));
    }
    CreateDirectoryW(dir.c_str(), nullptr);
}

std::wstring GetParentDirW(const std::wstring& p) {
    size_t pos = p.find_last_of(L"\\/");
    return pos == std::wstring::npos ? L"" : p.substr(0, pos);
}

std::wstring GetBaseNameW(const std::wstring& p) {
    size_t pos = p.find_last_of(L"\\/");
    return pos == std::wstring::npos ? p : p.substr(pos + 1);
}

std::string ToLowerAscii(std::string_view s) {
    std::string out(s);
    for (char& c : out) {
        if (c >= 'A' && c <= 'Z') c = static_cast<char>(c - 'A' + 'a');
    }
    return out;
}

std::string TrimAscii(std::string_view s) {
    size_t b = 0, e = s.size();
    while (b < e && (s[b] == ' ' || s[b] == '\t' || s[b] == '\r' || s[b] == '\n')) ++b;
    while (e > b && (s[e - 1] == ' ' || s[e - 1] == '\t' || s[e - 1] == '\r' || s[e - 1] == '\n')) --e;
    return std::string(s.substr(b, e - b));
}

bool ReadWholeFileW(const std::wstring& path, std::string& out) {
    HANDLE h = CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE,
                           nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (h == INVALID_HANDLE_VALUE) return false;
    LARGE_INTEGER sz{};
    if (!GetFileSizeEx(h, &sz) || sz.QuadPart < 0 || sz.QuadPart > 16 * 1024 * 1024) {
        CloseHandle(h);
        return false;
    }
    out.resize(static_cast<size_t>(sz.QuadPart));
    DWORD read = 0;
    BOOL ok = sz.QuadPart == 0 ? TRUE : ReadFile(h, out.data(), static_cast<DWORD>(out.size()), &read, nullptr);
    CloseHandle(h);
    if (!ok) return false;
    out.resize(read);
    return true;
}

bool WriteWholeFileW(const std::wstring& path, std::string_view content) {
    EnsureDirRecursiveW(GetParentDirW(path));
    std::wstring tmp = path + L".tmp";
    HANDLE h = CreateFileW(tmp.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (h == INVALID_HANDLE_VALUE) return false;
    DWORD written = 0;
    BOOL ok = content.empty() ? TRUE : WriteFile(h, content.data(), static_cast<DWORD>(content.size()), &written, nullptr);
    CloseHandle(h);
    if (!ok || written != content.size()) {
        DeleteFileW(tmp.c_str());
        return false;
    }
    return MoveFileExW(tmp.c_str(), path.c_str(), MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH) != 0;
}

// Seed the editable file once. The resource is never consulted for completion or expansion.
void EnsureSnippetFile(HMODULE module, const std::wstring& dataDir) {
    const auto path = dataDir + L"\\snippets.json";
    if (FileExistsW(path)) return;
    auto resource = FindResource(module, TEXT("FASTKEIL_SNIPPETS"), RT_RCDATA);
    if (!resource) return;
    const auto size = SizeofResource(module, resource);
    const auto bytes = LockResource(LoadResource(module, resource));
    if (!bytes || !size) return;

    HANDLE file = CreateFileW(path.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_NEW, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (file == INVALID_HANDLE_VALUE) return;
    DWORD written = 0;
    if (!WriteFile(file, bytes, size, &written, nullptr) || written != size) {
        LogMsg(1, "Could not write snippets.json");
    }
    CloseHandle(file);
}

} // namespace

void LogMsg(int level, const char* fmt, ...) {
    if (level > g_logLevel || g_logPath.empty()) return;

    char msgBuf[2048];
    va_list ap;
    va_start(ap, fmt);
    int n = std::vsnprintf(msgBuf, sizeof(msgBuf), fmt, ap);
    va_end(ap);
    if (n <= 0) return;

    SYSTEMTIME st{};
    GetLocalTime(&st);
    char lineBuf[2200];
    int len = std::snprintf(lineBuf, sizeof(lineBuf),
        "[%02u:%02u:%02u.%03u][T%lu][L%d] %s\r\n",
        st.wHour, st.wMinute, st.wSecond, st.wMilliseconds,
        static_cast<unsigned long>(GetCurrentThreadId()), level, msgBuf);
    if (len <= 0) return;

    std::lock_guard<std::mutex> lk(g_logMu);
    HANDLE h = CreateFileW(g_logPath.c_str(), FILE_APPEND_DATA, FILE_SHARE_READ | FILE_SHARE_WRITE,
                           nullptr, OPEN_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (h != INVALID_HANDLE_VALUE) {
        DWORD written = 0;
        WriteFile(h, lineBuf, static_cast<DWORD>(len), &written, nullptr);
        CloseHandle(h);
    }
}

ConfigManager& ConfigManager::Instance() {
    static ConfigManager inst;
    return inst;
}

void ConfigManager::Initialize(HMODULE selfModule) {
    if (initialized_) return;
    initialized_ = true;

    wchar_t buf[MAX_PATH * 4]{};
    if (GetModuleFileNameW(selfModule, buf, static_cast<DWORD>(std::size(buf))) > 0) {
        std::wstring dllPath = buf;
        cfg_.dllDir = GetParentDirW(dllPath);
        std::wstring base = GetBaseNameW(dllPath);
        std::string baseLower = ToLowerAscii(WideToUtf8(base));
        cfg_.isUvClang = (baseLower.find("uvclang") != std::string::npos);
    }
    if (GetModuleFileNameW(nullptr, buf, static_cast<DWORD>(std::size(buf))) > 0) {
        cfg_.uv4Dir = GetParentDirW(buf);
    }

    wchar_t localApp[MAX_PATH * 2]{};
    if (GetEnvironmentVariableW(L"LOCALAPPDATA", localApp, static_cast<DWORD>(std::size(localApp))) > 0) {
        cfg_.dataDir = std::wstring(localApp) + L"\\FastKeil";
    } else {
        cfg_.dataDir = cfg_.dllDir + L"\\FastKeilData";
    }
    EnsureDirRecursiveW(cfg_.dataDir);

    cfg_.logPath = cfg_.dataDir + L"\\clangd-bridge.log";
    cfg_.compatHeader = cfg_.dataDir + L"\\fastkeil_armcc_compat.h";

    // Locate armcc_intr.h next to UV4.exe or DLL
    for (const auto& dir : { cfg_.uv4Dir, cfg_.dllDir }) {
        if (!dir.empty()) {
            std::wstring p = dir + L"\\armcc_intr.h";
            if (FileExistsW(p)) {
                cfg_.armccIntrPath = p;
                break;
            }
        }
    }

    LoadIniSettings();
    if (cfg_.clangdPath.empty()) {
        cfg_.clangdPath = DiscoverClangd();
    }

    {
        std::lock_guard<std::mutex> lk(g_logMu);
        g_logLevel = cfg_.logLevel;
        g_logPath = cfg_.logPath;
    }

    LoadUvccIgnoreRules();
    EnsureArmccCompatHeader();
    if (cfg_.snippetsEnabled) EnsureSnippetFile(selfModule, cfg_.dataDir);

    LogMsg(1, "FastKeil.ClangdBridge initialized: isUvClang=%d abiProfile='%s' clangd='%s' uv4Dir='%s'",
           cfg_.isUvClang ? 1 : 0,
           cfg_.abiProfile.c_str(),
           WideToUtf8(cfg_.clangdPath).c_str(),
           WideToUtf8(cfg_.uv4Dir).c_str());
}

void ConfigManager::LoadIniSettings() {
    std::wstring iniPath = cfg_.dataDir + L"\\clangd-bridge.ini";
    std::string content;
    if (ReadWholeFileW(iniPath, content)) {
        size_t pos = 0;
        while (pos < content.size()) {
            size_t nl = content.find('\n', pos);
            if (nl == std::string::npos) nl = content.size();
            std::string line = TrimAscii(std::string_view(content).substr(pos, nl - pos));
            pos = nl + 1;
            if (line.empty() || line[0] == ';' || line[0] == '#' || line[0] == '[') continue;
            size_t eq = line.find('=');
            if (eq == std::string::npos) continue;
            std::string key = ToLowerAscii(TrimAscii(std::string_view(line).substr(0, eq)));
            std::string val = TrimAscii(std::string_view(line).substr(eq + 1));
            if (key == "clangd_path" && !val.empty()) {
                cfg_.clangdPath = Utf8ToWide(val);
            } else if (key == "log_level") {
                cfg_.logLevel = std::atoi(val.c_str());
            } else if (key == "snippets_enabled") {
                cfg_.snippetsEnabled = (std::atoi(val.c_str()) != 0);
            } else if (key == "auto_retrigger_completion") {
                cfg_.autoRetriggerCompletion = (std::atoi(val.c_str()) != 0);
            } else if (key == "auto_function_parens") {
                cfg_.autoFunctionParens = (std::atoi(val.c_str()) != 0);
            } else if (key == "abi_profile" && !val.empty()) {
                cfg_.abiProfile = ToLowerAscii(val);
            } else if (key == "extra_flags" && !val.empty()) {
                cfg_.extraUserFlags = ParseExtraFlags(val.c_str());
            }
        }
    }

    // Environment variable override for testing or forced ABI probing
    wchar_t envAbi[64]{};
    if (GetEnvironmentVariableW(L"FASTKEIL_KEIL_ABI", envAbi, static_cast<DWORD>(std::size(envAbi))) > 0) {
        std::string v = ToLowerAscii(TrimAscii(WideToUtf8(envAbi)));
        if (!v.empty()) cfg_.abiProfile = std::move(v);
    }
}

std::wstring ConfigManager::DiscoverClangd() {
    // 1. Environment variable override
    wchar_t envBuf[MAX_PATH * 4]{};
    if (GetEnvironmentVariableW(L"FASTKEIL_CLANGD_PATH", envBuf, static_cast<DWORD>(std::size(envBuf))) > 0) {
        if (FileExistsW(envBuf)) return envBuf;
    }

    // 2. Alongside DLL or %LOCALAPPDATA%\FastKeil\clangd\clangd.exe
    const std::wstring candidates[] = {
        cfg_.dllDir + L"\\clangd.exe",
        cfg_.dataDir + L"\\clangd\\clangd.exe",
        cfg_.dataDir + L"\\clangd\\bin\\clangd.exe",
        L"C:\\msys64\\ucrt64\\bin\\clangd.exe",
        L"C:\\msys64\\mingw64\\bin\\clangd.exe",
        L"C:\\Program Files\\LLVM\\bin\\clangd.exe",
        L"D:\\VisualStudio\\Software\\VC\\Tools\\Llvm\\x64\\bin\\clangd.exe",
        L"C:\\Program Files\\Microsoft Visual Studio\\2022\\Community\\VC\\Tools\\Llvm\\x64\\bin\\clangd.exe",
        L"C:\\Program Files\\Microsoft Visual Studio\\2022\\Professional\\VC\\Tools\\Llvm\\x64\\bin\\clangd.exe",
    };
    for (const auto& c : candidates) {
        if (!c.empty() && FileExistsW(c)) return c;
    }

    // 3. Search PATH
    wchar_t found[MAX_PATH * 4]{};
    if (SearchPathW(nullptr, L"clangd.exe", nullptr, static_cast<DWORD>(std::size(found)), found, nullptr) > 0) {
        return found;
    }
    return {};
}

void ConfigManager::LoadUvccIgnoreRules() {
    std::string content;
    for (const auto& dir : { cfg_.uv4Dir, cfg_.dllDir }) {
        if (!dir.empty() && ReadWholeFileW(dir + L"\\UVCC.ini", content)) break;
    }
    if (content.empty()) return;

    size_t pos = 0;
    while (pos < content.size()) {
        size_t nl = content.find('\n', pos);
        if (nl == std::string::npos) nl = content.size();
        std::string line = TrimAscii(std::string_view(content).substr(pos, nl - pos));
        pos = nl + 1;
        if (line.empty() || line[0] == ';' || line[0] == '[') continue;
        size_t semi = line.find(';');
        if (semi != std::string::npos) line = TrimAscii(std::string_view(line).substr(0, semi));
        size_t eq = line.find('=');
        if (eq == std::string::npos) continue;
        std::string mod = ToLowerAscii(TrimAscii(std::string_view(line).substr(0, eq)));
        std::string val = TrimAscii(std::string_view(line).substr(eq + 1));
        if (mod.empty() || val.empty()) continue;
        if (val == "*") {
            uvccIgnore_[mod].insert(0);
        } else {
            uint32_t ln = static_cast<uint32_t>(std::strtoul(val.c_str(), nullptr, 10));
            if (ln > 0) uvccIgnore_[mod].insert(ln);
        }
    }
}

void ConfigManager::EnsureArmccCompatHeader() {
    static constexpr const char* kCompat =
        "// Auto-generated by FastKeil.ClangdBridge for ARMCC/Keil compatibility\n"
        "#pragma once\n"
        "#pragma clang diagnostic ignored \"-Wunknown-pragmas\"\n"
        "#pragma clang diagnostic ignored \"-W#warnings\"\n"
        "#pragma clang diagnostic ignored \"-Winvalid-source-encoding\"\n"
        "#pragma clang diagnostic ignored \"-Wdollar-in-identifier-extension\"\n"
        "#ifndef __CC_ARM\n"
        "#define __CC_ARM 1\n"
        "#endif\n"
        "#ifndef __ARMCC_VERSION\n"
        "#define __ARMCC_VERSION 5060960\n"
        "#endif\n"
        // CMSIS guards ARMCC-only assembly function bodies with this macro.
        "#ifndef __NO_EMBEDDED_ASM\n"
        "#define __NO_EMBEDDED_ASM 1\n"
        "#endif\n"
        "#ifndef __align\n"
        "#define __align(x) __attribute__((aligned(x)))\n"
        "#endif\n"
        "#ifndef __ALIGNOF__\n"
        "#define __ALIGNOF__(x) __alignof__(x)\n"
        "#endif\n"
        "#ifndef __asm\n"
        "#define __asm __asm__\n"
        "#endif\n"
        "#ifndef __forceinline\n"
        "#define __forceinline static inline __attribute__((always_inline))\n"
        "#endif\n"
        "#ifndef __inline\n"
        "#define __inline inline\n"
        "#endif\n"
        "#ifndef __irq\n"
        "#define __irq\n"
        "#endif\n"
        "#ifndef __packed\n"
        "#define __packed __attribute__((packed))\n"
        "#endif\n"
        "#ifndef __pure\n"
        "#define __pure __attribute__((pure))\n"
        "#endif\n"
        "#ifndef __smc\n"
        "#define __smc(x)\n"
        "#endif\n"
        "#ifndef __svc\n"
        "#define __svc(x)\n"
        "#endif\n"
        "#ifndef __svc_indirect\n"
        "#define __svc_indirect(x)\n"
        "#endif\n"
        "#ifndef __svc_indirect_r7\n"
        "#define __svc_indirect_r7(x)\n"
        "#endif\n"
        "#ifndef __value_in_regs\n"
        "#define __value_in_regs\n"
        "#endif\n"
        "#ifndef __weak\n"
        "#define __weak __attribute__((weak))\n"
        "#endif\n"
        "#ifndef __writeonly\n"
        "#define __writeonly\n"
        "#endif\n"
        "#ifndef __softfp\n"
        "#define __softfp\n"
        "#endif\n"
        "#ifndef __at\n"
        "#define __at(x)\n"
        "#endif\n"
        "#ifndef __declspec\n"
        "#define __declspec(x)\n"
        "#endif\n"
        "#ifndef __int64\n"
        "#define __int64 long long\n"
        "#endif\n";

    std::string existing;
    if (!ReadWholeFileW(cfg_.compatHeader, existing) || existing != kCompat) {
        WriteWholeFileW(cfg_.compatHeader, kCompat);
    }
}

bool ConfigManager::ShouldIgnoreDiagnostic(std::string_view fileNameUtf8, uint32_t line1) const {
    size_t slash = fileNameUtf8.find_last_of("\\/");
    std::string base = ToLowerAscii(slash == std::string_view::npos ? fileNameUtf8 : fileNameUtf8.substr(slash + 1));
    auto it = uvccIgnore_.find(base);
    if (it == uvccIgnore_.end()) return false;
    return it->second.count(0) > 0 || it->second.count(line1) > 0;
}

std::vector<std::string> ConfigManager::ParsePackedHexList(const char* packed, bool stripQuotesAfterEq) {
    std::vector<std::string> out;
    if (!packed || !*packed) return out;

    std::string_view sv(packed);
    size_t pos = 0;
    while (pos + 4 <= sv.size()) {
        char hex[5] = { sv[pos], sv[pos + 1], sv[pos + 2], sv[pos + 3], '\0' };
        char* endPtr = nullptr;
        unsigned long len = std::strtoul(hex, &endPtr, 16);
        if (!endPtr || endPtr != hex + 4) {
            // Fallback: if someone passed plain semicolon-separated list (e.g. unit test), split by ';'
            break;
        }
        pos += 4;
        if (pos + len > sv.size()) break;
        std::string item(sv.substr(pos, len));
        pos += len;

        if (stripQuotesAfterEq) {
            size_t eq = item.find('=');
            if (eq != std::string::npos && eq + 2 < item.size() &&
                item[eq + 1] == '"' && item.back() == '"') {
                item.erase(item.size() - 1, 1);
                item.erase(eq + 1, 1);
            }
        }
        if (!item.empty()) {
            out.push_back(std::move(item));
        }
    }
    return out;
}

static void TokenizeFlags(std::string_view text, std::vector<std::string>& out, int depth) {
    if (depth > 4) return;
    size_t i = 0, n = text.size();
    while (i < n) {
        while (i < n && (text[i] == ' ' || text[i] == '\t' || text[i] == '\r' || text[i] == '\n')) ++i;
        if (i >= n) break;
        std::string tok;
        bool inQuote = false;
        while (i < n) {
            char c = text[i];
            if (c == '"') {
                inQuote = !inQuote;
                ++i;
            } else if (!inQuote && (c == ' ' || c == '\t' || c == '\r' || c == '\n')) {
                break;
            } else {
                tok.push_back(c);
                ++i;
            }
        }
        if (tok.empty()) continue;
        if (tok[0] == '@' && tok.size() > 1) {
            std::wstring respPath = AcpToWide(std::string_view(tok).substr(1));
            std::string respContent;
            if (ReadWholeFileW(respPath, respContent)) {
                TokenizeFlags(respContent, out, depth + 1);
            }
        } else {
            out.push_back(std::move(tok));
        }
    }
}

std::vector<std::string> ConfigManager::ParseExtraFlags(const char* extraFlags) {
    std::vector<std::string> out;
    if (!extraFlags || !*extraFlags) return out;
    TokenizeFlags(extraFlags, out, 0);
    return out;
}

static bool IsCppFileW(const std::wstring& pathW) {
    size_t dot = pathW.find_last_of(L'.');
    if (dot == std::wstring::npos) return false;
    std::string ext = ToLowerAscii(WideToUtf8(pathW.substr(dot)));
    return ext == ".cpp" || ext == ".cc" || ext == ".cxx" || ext == ".hpp" || ext == ".hh" || ext == ".hxx";
}

static std::string ResolveFlagPathUtf8(const std::string& rawAcp, const std::wstring& baseDir) {
    std::wstring w = AcpToWide(rawAcp);
    if (w.empty()) return {};
    bool isAbs = (w.size() >= 2 && w[1] == L':') || (w.size() >= 2 && w[0] == L'\\' && w[1] == L'\\');
    if (!isAbs && !baseDir.empty()) {
        w = baseDir + L"\\" + w;
    }
    return WideToUtf8(NormalizePathWide(w));
}

static void AppendExtraFlags(const std::vector<std::string>& rawTokens,
                             const std::wstring& baseDir,
                             std::vector<std::string>& args,
                             bool& hasTarget,
                             bool& hasStd) {
    for (size_t i = 0; i < rawTokens.size(); ++i) {
        const std::string& t = rawTokens[i];
        if (t == "-c" || t == "-save-temps" || t == "-MD" || t == "-MP" || t == "-MMD" ||
            t == "-g" || t == "-Wno-license-management" ||
            t.rfind("-gdwarf", 0) == 0 || t.rfind("-O", 0) == 0 ||
            t.rfind("-Wa,", 0) == 0 || t.rfind("-Wl,", 0) == 0 ||
            t.rfind("--diag_", 0) == 0 || t.rfind("-fdiagnostics-format", 0) == 0) {
            continue;
        }
        if (t == "-o" || t == "-MF" || t == "-MT" || t == "-MQ") {
            ++i;
            continue;
        }
        if (t == "--target=arm-arm-none-eabi" || t == "-target=arm-arm-none-eabi") {
            args.push_back("--target=arm-none-eabi");
            hasTarget = true;
            continue;
        }
        if (t == "-target" && i + 1 < rawTokens.size()) {
            std::string triple = rawTokens[++i];
            if (triple == "arm-arm-none-eabi") triple = "arm-none-eabi";
            args.push_back("--target=" + triple);
            hasTarget = true;
            continue;
        }
        if (t.rfind("--target=", 0) == 0) {
            hasTarget = true;
            args.push_back(AcpToUtf8(t));
            continue;
        }
        if (t == "--c99" || t == "--c90") {
            hasStd = true;
            args.push_back(t == "--c99" ? "-std=c99" : "-std=c90");
            continue;
        }
        if (t.rfind("-std=", 0) == 0) {
            hasStd = true;
            args.push_back(AcpToUtf8(t));
            continue;
        }
        if (t == "-I" && i + 1 < rawTokens.size()) {
            std::string p = ResolveFlagPathUtf8(rawTokens[++i], baseDir);
            if (!p.empty()) args.push_back("-I" + p);
            continue;
        }
        if (t.rfind("-I", 0) == 0 && t.size() > 2) {
            std::string p = ResolveFlagPathUtf8(t.substr(2), baseDir);
            if (!p.empty()) args.push_back("-I" + p);
            continue;
        }
        if (t == "-isystem" && i + 1 < rawTokens.size()) {
            std::string p = ResolveFlagPathUtf8(rawTokens[++i], baseDir);
            if (!p.empty()) {
                args.push_back("-isystem");
                args.push_back(p);
            }
            continue;
        }
        if (t == "-include" && i + 1 < rawTokens.size()) {
            std::string p = ResolveFlagPathUtf8(rawTokens[++i], baseDir);
            if (!p.empty()) {
                args.push_back("-include");
                args.push_back(p);
            }
            continue;
        }
        args.push_back(AcpToUtf8(t));
    }
    args.push_back("-Wno-pragma-once-outside-header");
}

static void AppendAc5Flags(const BridgeConfig& cfg,
                           bool isCpp,
                           bool hasStd,
                           std::vector<std::string>& args) {
    if (isCpp && !hasStd) {
        args.push_back("-std=gnu++98");
    }
    args.push_back("-nostdinc");
    if (isCpp) args.push_back("-nostdinc++");
    if (!cfg.compatHeader.empty() && FileExistsW(cfg.compatHeader)) {
        args.push_back("-include");
        args.push_back(WideToUtf8(cfg.compatHeader));
    }
    if (!cfg.armccIntrPath.empty() && FileExistsW(cfg.armccIntrPath)) {
        args.push_back("-include");
        args.push_back(WideToUtf8(cfg.armccIntrPath));
    }
}

std::vector<std::string> ConfigManager::BuildClangdArgs(
    const std::wstring& filePathW,
    const std::wstring& prjPathW,
    uint32_t compilerFlags,
    const char* defines,
    const char* includePaths,
    const char* preIncludes,
    const char* extraFlags) const {

    std::vector<std::string> args;
    const bool isCpp = ((compilerFlags & 0x2) != 0) || IsCppFileW(filePathW);
    args.push_back(isCpp ? "clang++" : "clang");

    const std::wstring baseDir = !prjPathW.empty() ? GetParentDirW(prjPathW) : GetParentDirW(filePathW);
    const auto tokens = ParseExtraFlags(extraFlags);
    const auto macros = ParsePackedHexList(defines, true);
    // UVAC also supplies extra flags, e.g. --c99 for ARM Compiler 5.
    const bool isAc5 = !cfg_.isUvClang && (tokens.empty() ||
        std::any_of(macros.begin(), macros.end(), [](const auto& m) {
            return m == "__CC_ARM" || m.starts_with("__CC_ARM=");
        }) || std::find(tokens.begin(), tokens.end(), "--c99") != tokens.end() ||
              std::find(tokens.begin(), tokens.end(), "--c90") != tokens.end());
    bool hasTarget = false;
    bool hasStd = false;

    if (!tokens.empty()) {
        AppendExtraFlags(tokens, baseDir, args, hasTarget, hasStd);
    }
    if (!hasTarget) {
        args.push_back("--target=arm-none-eabi");
    }
    if (isAc5) {
        AppendAc5Flags(cfg_, isCpp, hasStd, args);
    }

    for (const auto& inc : ParsePackedHexList(preIncludes, false)) {
        std::string p = ResolveFlagPathUtf8(inc, baseDir);
        if (!p.empty()) {
            args.push_back("-include");
            args.push_back(p);
        }
    }
    for (const auto& def : macros) {
        args.push_back("-D" + AcpToUtf8(def));
    }
    for (const auto& dir : ParsePackedHexList(includePaths, false)) {
        std::string p = ResolveFlagPathUtf8(dir, baseDir);
        if (!p.empty()) {
            args.push_back("-I" + p);
        }
    }
    for (const auto& uf : cfg_.extraUserFlags) {
        args.push_back(uf);
    }

    args.push_back("-ferror-limit=200");
    args.push_back(WideToUtf8(filePathW));
    return args;
}

void ConfigManager::RegisterProjectFiles(const std::wstring& prjPathW, const std::vector<std::wstring>& filesW) {
    std::lock_guard<std::mutex> lk(cdbMu_);
    const auto key = CanonicalKeyWide(prjPathW);
    auto& files = prjFiles_[key];
    if (files != filesW) {
        files = filesW;
        cdbByPrj_.erase(key);
    }
}

void ConfigManager::CloseProject(const std::wstring& prjPathW) {
    const auto key = CanonicalKeyWide(prjPathW);
    std::lock_guard<std::mutex> lk(cdbMu_);
    prjFiles_.erase(key);
    cdbByPrj_.erase(key);
}

void ConfigManager::ClearProjects() {
    std::lock_guard<std::mutex> lk(cdbMu_);
    prjFiles_.clear();
    cdbByPrj_.clear();
}

std::wstring ConfigManager::EnsureCompileCommandsDir(
    const std::wstring& prjPathW,
    const std::wstring& filePathW,
    const std::vector<std::string>& argsUtf8,
    bool& changed) {

    changed = false;
    std::wstring prjKey = !prjPathW.empty() ? CanonicalKeyWide(prjPathW) : CanonicalKeyWide(GetParentDirW(filePathW));
    std::wstring fileKey = CanonicalKeyWide(filePathW);
    std::wstring workDirW = !prjPathW.empty() ? GetParentDirW(prjPathW) : GetParentDirW(filePathW);
    if (workDirW.empty()) workDirW = cfg_.dataDir;

    std::string prjHash = Hex64(Fnv1a64(WideToUtf8(prjKey)));
    std::wstring cdbDir = cfg_.dataDir + L"\\cdb\\" + Utf8ToWide(prjHash);
    std::wstring cdbPath = cdbDir + L"\\compile_commands.json";

    // Compute hash of args
    std::string concat;
    for (const auto& a : argsUtf8) {
        concat.append(a);
        concat.push_back('\0');
    }
    uint64_t h = Fnv1a64(concat);

    std::lock_guard<std::mutex> lk(cdbMu_);
    auto& prjMap = cdbByPrj_[prjKey];
    auto it = prjMap.find(fileKey);
    if (it != prjMap.end() && it->second.hash == h && FileExistsW(cdbPath)) {
        return cdbDir;
    }

    CdbEntry entry;
    entry.fileUtf8 = WideToUtf8(filePathW);
    entry.dirUtf8 = WideToUtf8(workDirW);
    entry.argsUtf8 = argsUtf8;
    entry.hash = h;
    prjMap[fileKey] = std::move(entry);

    // Also seed any registered project files that don't have explicit entries yet (sharing flags)
    auto pfIt = prjFiles_.find(prjKey);
    if (pfIt != prjFiles_.end()) {
        for (const auto& pf : pfIt->second) {
            std::wstring k = CanonicalKeyWide(pf);
            if (prjMap.find(k) == prjMap.end()) {
                CdbEntry peer;
                peer.fileUtf8 = WideToUtf8(pf);
                peer.dirUtf8 = WideToUtf8(workDirW);
                peer.argsUtf8 = argsUtf8;
                if (!peer.argsUtf8.empty()) peer.argsUtf8.back() = peer.fileUtf8;
                peer.hash = 0; // placeholder until file gets its own exact flags
                prjMap[k] = std::move(peer);
            }
        }
    }

    JsonValue arr = JsonValue::Array();
    for (const auto& [fk, e] : prjMap) {
        JsonValue obj = JsonValue::Object();
        obj["directory"] = e.dirUtf8;
        obj["file"] = e.fileUtf8;
        JsonValue jArgs = JsonValue::Array();
        for (const auto& a : e.argsUtf8) jArgs.Push(a);
        obj["arguments"] = std::move(jArgs);
        arr.Push(std::move(obj));
    }

    if (WriteWholeFileW(cdbPath, arr.Dump())) {
        changed = true;
        LogMsg(2, "Wrote compile_commands.json (%zu entries) -> %s", prjMap.size(), WideToUtf8(cdbPath).c_str());
    }
    return cdbDir;
}

} // namespace fk
