#include "abi_adapter.h"
#include "completion_service.h"
#include "config.h"
#include "editor_assist.h"
#include "encoding.h"
#include "keil_abi_v543.h"
#include "keil_version.h"
#include "mini_json.h"
#include "scintilla_bridge.h"

#include <windows.h>
#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <cstring>
#include <fstream>
#include <iterator>
#include <mutex>
#include <string>
#include <vector>

namespace {

std::mutex g_cbMu;
std::condition_variable g_cbCv;
std::atomic<int> g_ccCount{ 0 };
std::atomic<int> g_synCount{ 0 };
std::string g_lastCompletion;
std::string g_lastCalltip;
int32_t g_lastHlStart = -1;
int32_t g_lastHlEnd = -1;
size_t g_lastDiagFiles = 0;
size_t g_lastDiagCount = 0;
std::string g_firstDiagMsg;
int32_t g_firstDiagLine = -1;
int32_t g_firstDiagSev = -1;

int __cdecl MockUvCallback(int msgId, void* param) {
    auto* data = static_cast<fk::abi::v543::TUData*>(param);
    if (!data) return 0;
    WaitForSingleObject(data->hMutex, INFINITE);
    {
        std::lock_guard<std::mutex> lk(g_cbMu);
        if (msgId == 0x4c) {
            g_lastCompletion = data->completionList;
            g_lastCalltip = data->calltipResult;
            g_lastHlStart = data->calltipHighlightStart;
            g_lastHlEnd = data->calltipHighlightEnd;
            g_ccCount.fetch_add(1);
        } else if (msgId == 0x49) {
            g_lastDiagFiles = data->diagMap.size();
            g_lastDiagCount = 0;
            g_firstDiagMsg.clear();
            g_firstDiagLine = -1;
            g_firstDiagSev = -1;
            for (const auto& [file, vec] : data->diagMap) {
                g_lastDiagCount += vec.size();
                if (g_firstDiagMsg.empty() && !vec.empty()) {
                    g_firstDiagMsg = vec[0].message;
                    g_firstDiagLine = vec[0].line;
                    g_firstDiagSev = vec[0].severity;
                }
            }
            g_synCount.fetch_add(1);
        }
    }
    ReleaseMutex(data->hMutex);
    g_cbCv.notify_all();
    return 1;
}

static std::string PackHex(const std::vector<std::string>& items) {
    std::string out;
    for (const auto& s : items) {
        char hex[8];
        std::snprintf(hex, sizeof(hex), "%04X", static_cast<unsigned>(s.size()));
        out.append(hex, 4);
        out.append(s);
    }
    return out;
}

static void WriteFileBytesW(const std::wstring& path, std::string_view bytes) {
    HANDLE h = CreateFileW(path.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (h != INVALID_HANDLE_VALUE) {
        DWORD w = 0;
        WriteFile(h, bytes.data(), static_cast<DWORD>(bytes.size()), &w, nullptr);
        CloseHandle(h);
    }
}

} // namespace

int main() {
    SetConsoleOutputCP(CP_UTF8);

    // The hook tests edit and delete snippets.json. Isolate even a direct run outside CTest.
    wchar_t tmpBase[MAX_PATH]{};
    DWORD tmpLen = GetTempPathW(MAX_PATH, tmpBase);
    if (!tmpLen || tmpLen >= MAX_PATH) return 1;
    const std::wstring testAppData = std::wstring(tmpBase) + L"FastKeil_BridgeTest";
    if (!SetEnvironmentVariableW(L"LOCALAPPDATA", testAppData.c_str())) return 1;
    const std::wstring snippetsPath = testAppData + L"\\FastKeil\\snippets.json";
    DeleteFileW(snippetsPath.c_str());

    // Enable verbose logging during test
    HMODULE dll = LoadLibraryW(L"FastKeil.ClangdBridge.dll");
    if (!dll) {
        std::printf("FAIL: LoadLibraryW(FastKeil.ClangdBridge.dll) failed (%lu)\n",
                    static_cast<unsigned long>(GetLastError()));
        return 1;
    }

    using InitDllFn = int(__cdecl*)(int, const char*, const char*, const char*);
    using FuncAvailFn = int(__cdecl*)(int);
    using CreateTransUnitFn = fk::abi::v543::TUData*(__cdecl*)(int, const char*, const char*);
    using GetCodeCompletionFn = const char*(__cdecl*)(const char*, const std::vector<fk::abi::v543::UvUnsavedFile>*);
    using CheckSyntaxFn = void(__cdecl*)(const char*, const std::vector<fk::abi::v543::UvUnsavedFile>*);
    using RemoveFn = void(__cdecl*)(const char*);

    auto pInitDll = reinterpret_cast<InitDllFn>(GetProcAddress(dll, "InitDll"));
    auto pFuncAvail = reinterpret_cast<FuncAvailFn>(GetProcAddress(dll, "FuncAvail"));
    auto pCreateTU = reinterpret_cast<CreateTransUnitFn>(GetProcAddress(dll, "CreateTransUnit"));
    auto pGetCC = reinterpret_cast<GetCodeCompletionFn>(GetProcAddress(dll, "GetCodeCompletion"));
    auto pCheckSyntax = reinterpret_cast<CheckSyntaxFn>(GetProcAddress(dll, "CheckSyntax"));
    auto pRemove = reinterpret_cast<RemoveFn>(GetProcAddress(dll, "Remove"));

    if (!pInitDll || !pFuncAvail || !pCreateTU || !pGetCC || !pCheckSyntax || !pRemove) {
        std::printf("FAIL: Missing required exports\n");
        return 1;
    }

    if (pInitDll(1, nullptr, nullptr, nullptr) != 1 || pFuncAvail(1) != 1 || pFuncAvail(2) != 0) {
        std::printf("FAIL: InitDll / FuncAvail unexpected return\n");
        return 1;
    }
    std::printf("[PASS] InitDll & FuncAvail\n");

    // Create a temporary workspace with CHINESE folder names!
    std::wstring rootW = std::wstring(tmpBase) + L"FastKeil_中文路径测试";
    std::wstring incDirW = rootW + L"\\中文头文件目录";
    std::wstring srcDirW = rootW + L"\\工程源码";
    CreateDirectoryW(rootW.c_str(), nullptr);
    CreateDirectoryW(incDirW.c_str(), nullptr);
    CreateDirectoryW(srcDirW.c_str(), nullptr);

    std::wstring headerPathW = incDirW + L"\\my_hal.h";
    std::wstring mainPathW = srcDirW + L"\\main.c";
    std::wstring prjPathW = rootW + L"\\测试工程.uvprojx";

    // AC5 passes --c99 via the same extraFlags field used by AC6.
    auto& config = fk::ConfigManager::Instance();
    config.Initialize(dll);
    const auto ac5Defines = PackHex({"__CC_ARM", "__ARMCC_VERSION=560000"});
    auto args = config.BuildClangdArgs(mainPathW, prjPathW, 0, ac5Defines.c_str(), nullptr, nullptr, "--c99");
    auto hasArg = [&](const std::string& s) { return std::find(args.begin(), args.end(), s) != args.end(); };
    if (!hasArg("-std=c99") || hasArg("--c99") || !hasArg(fk::WideToUtf8(config.Config().compatHeader))) {
        std::printf("FAIL: AC5 C99 arguments lost ARMCC compatibility\n");
        return 1;
    }
    args = config.BuildClangdArgs(mainPathW, prjPathW, 0, nullptr, nullptr, nullptr, "--target=arm-arm-none-eabi -std=c11");
    if (!hasArg("-std=c11") || hasArg("-nostdinc") || hasArg(fk::WideToUtf8(config.Config().compatHeader))) {
        std::printf("FAIL: AC6 received AC5 compatibility flags\n");
        return 1;
    }

    const char* headerCode =
        "#pragma once\n"
        "typedef struct {\n"
        "    unsigned int MODER;\n"
        "    unsigned int ODR;\n"
        "    unsigned int IDR;\n"
        "} GPIO_TypeDef;\n"
        "int HAL_GPIO_WritePin(GPIO_TypeDef* GPIOx, unsigned short Pin, int PinState);\n";
    WriteFileBytesW(headerPathW, headerCode);

    // Source file containing Chinese GBK comments + struct pointer + function call
    std::string mainUtf8 =
        "#include \"my_hal.h\"\n"
        "/* 中文注释测试：GPIO 操作 */\n"
        "void test_func(GPIO_TypeDef* gpio) {\n"
        "    /* 行内中文 */ gpio->\n"
        "}\n";
    // Encode as CP_ACP (GBK on Chinese Windows) to test real Keil MBCS editor buffer!
    std::string mainAcpBuf = fk::Utf8ToAcp(mainUtf8);
    WriteFileBytesW(mainPathW, mainAcpBuf);

    std::string mainPathAcp = fk::WideToAcp(mainPathW);
    std::string prjPathAcp = fk::WideToAcp(prjPathW);
    std::string incPacked = PackHex({ fk::WideToAcp(incDirW) });
    std::string defPacked = PackHex({ "STM32F407xx", "USE_HAL_DRIVER" });

    // --- TEST 1: Struct pointer completion in Chinese path + GBK buffer ---
    fk::abi::v543::TUData* ccData = pCreateTU(2, mainPathAcp.c_str(), prjPathAcp.c_str());
    if (!ccData) {
        std::printf("FAIL: CreateTransUnit(CC) returned null\n");
        return 1;
    }

    // Find exact 1-based byte column right after "gpio->" on line 4 of mainAcpBuf
    size_t posArrow = mainAcpBuf.find("gpio->");
    size_t lineStart = mainAcpBuf.rfind('\n', posArrow) + 1;
    uint32_t col1 = static_cast<uint32_t>((posArrow + 6 - lineStart) + 1);

    ccData->callback = MockUvCallback;
    ccData->line = 4;
    ccData->column = col1;
    ccData->listSeparator = ' ';
    ccData->triggerChar = '>';
    ccData->defines = defPacked.c_str();
    ccData->includePaths = incPacked.c_str();

    std::vector<fk::abi::v543::UvUnsavedFile> unsaved = {
        { mainPathAcp.c_str(), mainAcpBuf.data(), static_cast<uint32_t>(mainAcpBuf.size()), 0, {} }
    };

    int prevCc = g_ccCount.load();
    auto t0 = std::chrono::steady_clock::now();
    pGetCC(mainPathAcp.c_str(), &unsaved);
    {
        std::unique_lock<std::mutex> lk(g_cbMu);
        if (!g_cbCv.wait_for(lk, std::chrono::seconds(8), [&] { return g_ccCount.load() > prevCc; })) {
            std::printf("FAIL: Timed out waiting for completion callback 0x4c\n");
            return 1;
        }
    }
    auto coldMs = std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - t0).count();
    std::printf("[INFO] Cold completion (%lld ms): '%s'\n", static_cast<long long>(coldMs), g_lastCompletion.c_str());
    if (g_lastCompletion.find("MODER?0") == std::string::npos ||
        g_lastCompletion.find("ODR?0") == std::string::npos ||
        g_lastCompletion.find("IDR?0") == std::string::npos) {
        std::printf("FAIL: Expected MODER?0, ODR?0, IDR?0 in completion list\n");
        return 1;
    }
    std::printf("[PASS] Chinese path + GBK buffer struct member completion!\n");

    // --- TEST 2: Warm completion latency benchmark ---
    prevCc = g_ccCount.load();
    t0 = std::chrono::steady_clock::now();
    pGetCC(mainPathAcp.c_str(), &unsaved);
    {
        std::unique_lock<std::mutex> lk(g_cbMu);
        if (!g_cbCv.wait_for(lk, std::chrono::seconds(5), [&] { return g_ccCount.load() > prevCc; }) ||
            g_lastCompletion.find("MODER?0") == std::string::npos) {
            std::printf("FAIL: Missing warm completion callback or member\n");
            return 1;
        }
    }
    auto warmMs = std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - t0).count();
    std::printf("[PASS] Warm completion latency: %lld ms\n", static_cast<long long>(warmMs));

    // --- TEST 3: Function calltip / signatureHelp (actionKind = 4) ---
    std::string callUtf8 =
        "#include \"my_hal.h\"\n"
        "void test_func(GPIO_TypeDef* gpio) {\n"
        "    HAL_GPIO_WritePin(gpio, \n"
        "}\n";
    std::vector<fk::abi::v543::UvUnsavedFile> unsavedCall = {
        { mainPathAcp.c_str(), callUtf8.data(), static_cast<uint32_t>(callUtf8.size()), 0, {} }
    };
    ccData = pCreateTU(4, mainPathAcp.c_str(), prjPathAcp.c_str());
    ccData->callback = MockUvCallback;
    ccData->line = 3;
    ccData->column = 29; // right after "HAL_GPIO_WritePin(gpio, "
    ccData->triggerChar = ',';
    ccData->defines = defPacked.c_str();
    ccData->includePaths = incPacked.c_str();
    std::strcpy(ccData->currentWord, "HAL_GPIO_WritePin");

    prevCc = g_ccCount.load();
    pGetCC(mainPathAcp.c_str(), &unsavedCall);
    {
        std::unique_lock<std::mutex> lk(g_cbMu);
        if (!g_cbCv.wait_for(lk, std::chrono::seconds(5), [&] { return g_ccCount.load() > prevCc; })) {
            std::printf("FAIL: Timed out waiting for calltip callback\n");
            return 1;
        }
    }
    std::printf("[INFO] Calltip: '%s' highlight=[%d, %d]\n", g_lastCalltip.c_str(), g_lastHlStart, g_lastHlEnd);
    if (g_lastCalltip.find("HAL_GPIO_WritePin") == std::string::npos || g_lastHlStart < 0 || g_lastHlEnd <= g_lastHlStart) {
        std::printf("FAIL: Calltip missing expected signature or highlight range\n");
        return 1;
    }
    std::printf("[PASS] Function parameter calltip + highlight!\n");

    // --- TEST 4: Dynamic syntax check (CheckSyntax -> callback 0x49) ---
    std::string badCode =
        "#include \"my_hal.h\"\n"
        "void test_func(GPIO_TypeDef* gpio) {\n"
        "    int x = unknown_symbol_123;\n"
        "}\n";
    std::vector<fk::abi::v543::UvUnsavedFile> unsavedBad = {
        { mainPathAcp.c_str(), badCode.data(), static_cast<uint32_t>(badCode.size()), 0, {} }
    };
    fk::abi::v543::TUData* synData = pCreateTU(7, mainPathAcp.c_str(), prjPathAcp.c_str());
    synData->callback = MockUvCallback;
    synData->defines = defPacked.c_str();
    synData->includePaths = incPacked.c_str();

    int prevSyn = g_synCount.load();
    pCheckSyntax(mainPathAcp.c_str(), &unsavedBad);
    {
        std::unique_lock<std::mutex> lk(g_cbMu);
        if (!g_cbCv.wait_for(lk, std::chrono::seconds(6), [&] { return g_synCount.load() > prevSyn; })) {
            std::printf("FAIL: Timed out waiting for CheckSyntax callback 0x49\n");
            return 1;
        }
    }
    std::printf("[INFO] CheckSyntax: files=%zu diags=%zu first=(sev=%d line=%d msg='%s')\n",
                g_lastDiagFiles, g_lastDiagCount, g_firstDiagSev, g_firstDiagLine, g_firstDiagMsg.c_str());
    if (g_lastDiagCount == 0 || g_firstDiagLine != 3 || g_firstDiagSev != 2) {
        std::printf("FAIL: CheckSyntax did not report expected error on line 3\n");
        return 1;
    }
    std::printf("[PASS] Dynamic syntax checking (CheckSyntax)!\n");

    // --- TEST 5: Exercise the actual snippets.json seeded by the deployed DLL. ---
    std::string defaultJson;
    {
        std::ifstream input(snippetsPath.c_str(), std::ios::binary);
        defaultJson.assign(std::istreambuf_iterator<char>(input), std::istreambuf_iterator<char>());
        fk::SnippetTemplates defaults;
        if (!fk::ParseSnippetsJson(defaultJson, defaults)) {
            std::printf("FAIL: missing or invalid default snippets.json\n");
            return 1;
        }
        fk::ExpandedSnippet s;
        for (const char* key : {"if", "ife", "else", "elif", "while", "for", "fori", "do",
                                "switch", "struct", "enum", "doxyd", "cmix"}) {
            if (!fk::ExpandCppSnippet(key, "", "    ", "\n", s, defaults, "example.h") || s.text.empty()) {
                std::printf("FAIL: missing default snippet '%s'\n", key);
                return 1;
            }
        }
        if (!fk::ExpandCppSnippet("if", "    ", "  ", "\r\n", s, defaults) ||
            s.text != "if () {\r\n      \r\n    }" || s.caretOffset != 4) {
            std::printf("FAIL: 'if' snippet mismatch: '%s' caret=%zu\n", s.text.c_str(), s.caretOffset);
            return 1;
        }
        if (!fk::ExpandCppSnippet("switch", "\t", "\t", "\n", s, defaults) ||
            s.text.find("switch () {\n\t\tcase :") == std::string::npos || s.caretOffset != 8) {
            std::printf("FAIL: 'switch' snippet mismatch\n");
            return 1;
        }
        if (!fk::ExpandCppSnippet("while", "  ", "  ", "\r\n", s, defaults) || s.caretOffset != 7) {
            std::printf("FAIL: 'while' snippet mismatch\n");
            return 1;
        }
        if (fk::ExpandCppSnippet("not_a_snippet", "", "    ", "\n", s, defaults)) {
            std::printf("FAIL: unexpected snippet match\n");
            return 1;
        }
        std::printf("[PASS] C/C++ Snippet expansion templates (if/while/switch/...)!\n");
    }

    // --- TEST 6: Prefix completion (actionKind=1 with column at word start, caretCol at word end) ---
    {
        std::string prefixCode =
            "#include \"my_hal.h\"\n"
            "void test_func(GPIO_TypeDef* gpio) {\n"
            "    HAL_G\n"
            "}\n";
        std::vector<fk::abi::v543::UvUnsavedFile> unsavedPrefix = {
            { mainPathAcp.c_str(), prefixCode.data(), static_cast<uint32_t>(prefixCode.size()), 0, {} }
        };
        ccData = pCreateTU(1, mainPathAcp.c_str(), prjPathAcp.c_str());
        ccData->callback = MockUvCallback;
        ccData->line = 3;
        ccData->column = 5;     // start of "HAL_G"
        ccData->caretLine = 3;
        ccData->caretCol = 10;  // end of "HAL_G"
        ccData->listSeparator = ' ';
        ccData->triggerChar = 0;
        ccData->defines = defPacked.c_str();
        ccData->includePaths = incPacked.c_str();

        prevCc = g_ccCount.load();
        pGetCC(mainPathAcp.c_str(), &unsavedPrefix);
        {
            std::unique_lock<std::mutex> lk(g_cbMu);
            if (!g_cbCv.wait_for(lk, std::chrono::seconds(5), [&] { return g_ccCount.load() > prevCc; })) {
                std::printf("FAIL: Timed out waiting for actionKind=1 prefix completion\n");
                return 1;
            }
        }
        if (g_lastCompletion.find("HAL_GPIO_WritePin?1") == std::string::npos) {
            std::printf("FAIL: Expected HAL_GPIO_WritePin?1 in prefix completion, got '%s'\n", g_lastCompletion.c_str());
            return 1;
        }
        std::printf("[PASS] actionKind=1 prefix completion (HAL_G -> HAL_GPIO_WritePin?1)!\n");
    }

    // --- TEST 7: Tab-indented line where caretCol (visual) > line byte length ---
    {
        std::string tabCode =
            "#include \"my_hal.h\"\n"
            "void test_func(GPIO_TypeDef* gpio) {\n"
            "\tHAL_G\n"
            "}\n";
        std::vector<fk::abi::v543::UvUnsavedFile> unsavedTab = {
            { mainPathAcp.c_str(), tabCode.data(), static_cast<uint32_t>(tabCode.size()), 0, {} }
        };
        ccData = pCreateTU(1, mainPathAcp.c_str(), prjPathAcp.c_str());
        ccData->callback = MockUvCallback;
        ccData->line = 3;
        ccData->column = 2;     // 1-based byte col after '\t'
        ccData->caretLine = 3;
        ccData->caretCol = 10;  // 1-based VISUAL col (4-space tab + 5 chars + 1 = 10 > byte len 6!)
        ccData->listSeparator = ' ';
        ccData->triggerChar = 0;
        ccData->defines = defPacked.c_str();
        ccData->includePaths = incPacked.c_str();

        prevCc = g_ccCount.load();
        pGetCC(mainPathAcp.c_str(), &unsavedTab);
        {
            std::unique_lock<std::mutex> lk(g_cbMu);
            if (!g_cbCv.wait_for(lk, std::chrono::seconds(5), [&] { return g_ccCount.load() > prevCc; })) {
                std::printf("FAIL: Timed out waiting for tab-indented completion\n");
                return 1;
            }
        }
        if (g_lastCompletion.find("HAL_GPIO_WritePin?1") == std::string::npos ||
            g_lastCompletion.find("GPIO_TypeDef") != std::string::npos) {
            std::printf("FAIL: Tab-indented completion did not filter by 'HAL_G': '%s'\n", g_lastCompletion.c_str());
            return 1;
        }
        std::printf("[PASS] Tab-indented prefix completion (visual caretCol > byte len)!\n");
    }

    // --- TEST 8: UTF-8 BOM, UTF-16 fallback position mapping, custom snippets.json, mini_json ---
    {
        // UTF-8 BOM stripping and line-1 position roundtrip
        std::string bomBuf = "\xEF\xBB\xBF/* 中文 */ int x = 1;\n";
        bool wasAcp = true;
        std::string stripped = fk::ConvertBufferToUtf8(bomBuf, wasAcp);
        if (wasAcp || stripped.rfind("/* ", 0) != 0) {
            std::printf("FAIL: UTF-8 BOM stripping failed\n");
            return 1;
        }
        size_t xByteOff = bomBuf.find("int");
        fk::LspPos lpUtf8 = fk::MapKeilPosToLsp(bomBuf, false, 1, static_cast<uint32_t>(xByteOff + 1), true);
        fk::KeilPos kpUtf8 = fk::MapLspPosToKeil(bomBuf, false, lpUtf8.line, lpUtf8.character, true);
        if (kpUtf8.line != 1 || kpUtf8.column != static_cast<uint32_t>(xByteOff + 1)) {
            std::printf("FAIL: UTF-8 BOM roundtrip mismatch (%u:%u vs %zu)\n", kpUtf8.line, kpUtf8.column, xByteOff + 1);
            return 1;
        }
        fk::LspPos lpUtf16 = fk::MapKeilPosToLsp(bomBuf, false, 1, static_cast<uint32_t>(xByteOff + 1), false);
        fk::KeilPos kpUtf16 = fk::MapLspPosToKeil(bomBuf, false, lpUtf16.line, lpUtf16.character, false);
        if (kpUtf16.line != 1 || kpUtf16.column != static_cast<uint32_t>(xByteOff + 1)) {
            std::printf("FAIL: UTF-16 fallback roundtrip mismatch (%u:%u vs %zu)\n", kpUtf16.line, kpUtf16.column, xByteOff + 1);
            return 1;
        }

        // JSON strings are decoded once. Preserve visual indentation and C/C++ operators.
        fk::SnippetTemplates custom;
        fk::ExpandedSnippet es;
        if (!fk::ParseSnippetsJson("\xEF\xBB\xBF" R"json({
            "Set Bit": {"prefix":["set_bit","setbit"],"body":["REG |= (1U << $0);"]},
            "Old If": {"prefix":"if","body":"old"},
            "If": {"prefix":"if","body":["if (a || b) {","    $0","","}"]},
            "Log": {"prefix":"log","body":["printf(\"状态=%d\\n\", x);"],"description":"日志"},
            "Guard": {"prefix":"guard","body":["// ${TM_FILENAME}","#ifndef ${TM_FILENAME_BASE:/upcase}_H","$0"]}
        })json", custom) || custom.size() != 5 || custom.at("setbit") != custom.at("set_bit") ||
            !fk::ExpandCppSnippet("set_bit", "", "", "\n", es, custom) ||
            es.text != "REG |= (1U << );" || es.caretOffset != es.text.find(')') ||
            !fk::ExpandCppSnippet("if", "  ", "\t", "\r\n", es, custom) ||
            es.text != "if (a || b) {\r\n      \r\n  \r\n  }" || es.caretOffset != es.text.find("\r\n") + 8 ||
            !fk::ExpandCppSnippet("log", "", "", "\n", es, custom) ||
            es.text != "printf(\"状态=%d\\n\", x);" || es.caretOffset != es.text.size() ||
            !fk::ExpandCppSnippet("guard", "", "    ", "\n", es, custom, "my_hal.h") ||
            es.text != "// my_hal.h\n#ifndef MY_HAL_H\n" || es.caretOffset != es.text.size()) {
            std::printf("FAIL: snippets.json body lines, aliases, variables, overrides or caret placement\n");
            return 1;
        }
        if (fk::ParseSnippetsJson(R"({"Bad":{"prefix":"bad","body":[1]}})", custom) ||
            fk::ParseSnippetsJson(R"({"Bad":{"prefix":"a b","body":"invalid"}})", custom) ||
            !custom.contains("guard") || !fk::ParseSnippetsJson("{}", custom) || !custom.empty()) {
            std::printf("FAIL: malformed snippets.json should preserve the previous snapshot, {} should clear it\n");
            return 1;
        }

        // mini_json vector-object roundtrip & last-key-wins semantics
        fk::JsonValue parsed;
        if (!fk::JsonValue::Parse("{\"a\":1,\"b\":\"hi\\n\\u4E2D\",\"a\":2}", parsed) ||
            !parsed.Get("a") || parsed.Get("a")->AsInt() != 2 ||
            !parsed.Get("b") || parsed.Get("b")->AsString() != "hi\n\xE4\xB8\xAD") {
            std::printf("FAIL: mini_json vector-object test failed\n");
            return 1;
        }

        // Direct popup filtering (suppress exact single match, keep multi-match)
        if (!fk::JsonValue::Parse(R"([{"label":"for"},{"label":"foo","kind":3}])", parsed) ||
            fk::JoinCompletionItems(fk::BuildSortedCompletionItems(parsed, nullptr, {"for", "fori", "foo"}), ';')
                != "foo?1;for;fori") {
            std::printf("FAIL: snippet candidates should preserve icons, order and unique names\n");
            return 1;
        }
        std::vector<std::string> items = { "HAL_GPIO_Init?1", "HAL_GPIO_WritePin?1", "GPIO_TypeDef?0" };
        std::vector<std::string> filt;
        if (!fk::FilterDirectPopupItems(items, "HAL_GPIO_", filt) || filt.size() != 2) {
            std::printf("FAIL: FilterDirectPopupItems multi-match failed\n");
            return 1;
        }
        if (fk::FilterDirectPopupItems(items, "HAL_GPIO_Init", filt)) {
            std::printf("FAIL: FilterDirectPopupItems should suppress exact single match\n");
            return 1;
        }
        if (!fk::FilterDirectPopupItems({"task"}, "task", filt, true) || filt.size() != 1) {
            std::printf("FAIL: exact snippet still needs a Tab expansion\n");
            return 1;
        }

        std::printf("[PASS] UTF-8 BOM, UTF-16 fallback, custom snippets.json, mini_json, and direct filter!\n");
    }

    // --- TEST 9: Multi-version Keil ABI detection & adapter safety ---
    {
        fk::abi::KeilHostInfo uv543;
        uv543.hostExeNameLower = L"uv4.exe";
        uv543.isUv4Host = true;
        uv543.hasFileVersion = true;
        uv543.major = 5;
        uv543.minor = 43;
        uv543.build = 1;
        uv543.versionString = "5.43.1.0";

        fk::abi::KeilHostInfo uv533 = uv543;
        uv533.minor = 33;
        uv533.build = 0;
        uv533.versionString = "5.33.0.0";

        fk::abi::KeilHostInfo uv520 = uv543;
        uv520.minor = 20;
        uv520.build = 0;
        uv520.versionString = "5.20.0.0";

        fk::abi::KeilHostInfo testHost;
        testHost.hostExeNameLower = L"bridge_test.exe";
        testHost.isUv4Host = false;

        if (fk::abi::ResolveAbiProfile(uv543, "auto") != fk::abi::AbiProfileId::V543) {
            std::printf("FAIL: Expected UV4 5.43.1.0 to resolve to V543\n");
            return 1;
        }
        if (fk::abi::ResolveAbiProfile(uv533, "auto") != fk::abi::AbiProfileId::V533) {
            std::printf("FAIL: Expected verified UV4 5.33.0.0 to resolve to V533\n");
            return 1;
        }
        if (fk::abi::ResolveAbiProfile(uv520, "auto") != fk::abi::AbiProfileId::Unsupported) {
            std::printf("FAIL: Expected unverified UV4 5.20.0.0 to fail safely to Unsupported\n");
            return 1;
        }
        if (fk::abi::ResolveAbiProfile(uv520, "v533") != fk::abi::AbiProfileId::V533) {
            std::printf("FAIL: Expected explicit override 'v533' to force V533\n");
            return 1;
        }
        if (fk::abi::ResolveAbiProfile(testHost, "auto") != fk::abi::AbiProfileId::V543) {
            std::printf("FAIL: Expected non-UV4 test host to default to V543\n");
            return 1;
        }

        auto unsup = fk::abi::CreateAbiAdapter(fk::abi::AbiProfileId::Unsupported, uv520);
        if (!unsup || unsup->IsSupported() || unsup->CreateTuHandle() != nullptr) {
            std::printf("FAIL: UnsupportedAbiAdapter must be a safe no-op\n");
            return 1;
        }

        auto v533Adapter = fk::abi::CreateAbiAdapter(fk::abi::AbiProfileId::V533, uv533);
        if (!v533Adapter || !v533Adapter->IsSupported() || std::strcmp(v533Adapter->ProfileName(), "v533") != 0) {
            std::printf("FAIL: V533 adapter creation/name mismatch\n");
            return 1;
        }

        auto v543Adapter = fk::abi::CreateAbiAdapter(fk::abi::AbiProfileId::V543, uv543);
        auto handle = v543Adapter->CreateTuHandle();
        if (!v543Adapter->IsSupported() || !handle || !handle->RawAbiPtr()) {
            std::printf("FAIL: V543AbiAdapter failed to allocate TU handle\n");
            return 1;
        }
        handle->ResetForAction(7, "C:\\test\\a.c", "C:\\test\\p.uvprojx");
        fk::SyntaxOutcome synOut;
        synOut.ok = true;
        fk::InternalDiag diag;
        diag.severity = 2;
        diag.line = 12;
        diag.column = 4;
        diag.messageAcp = "test error";
        diag.filePathAcp = "C:\\test\\a.c";
        synOut.diagnostics.push_back(diag);
        handle->PublishDiagnostics(synOut);
        auto* rawTu = static_cast<fk::abi::v543::TUData*>(handle->RawAbiPtr());
        if (rawTu->diagMap.size() != 1 || rawTu->diagMap["C:\\test\\a.c"].size() != 1 ||
            rawTu->diagMap["C:\\test\\a.c"][0].line != 12 || rawTu->diagMap["C:\\test\\a.c"][0].message != "test error") {
            std::printf("FAIL: V543TuHandle PublishDiagnostics mapping mismatch\n");
            return 1;
        }
        std::printf("[PASS] Multi-version ABI profile resolution & adapter layer!\n");
    }

    // --- TEST 10: Callable completion detection & auto function "()" insertion guards ---
    {
        fk::JsonValue lspResp;
        const char* sampleJson =
            "{\"items\":["
            "{\"label\":\" HAL_GPIO_WritePin(GPIO_TypeDef *GPIOx, unsigned short Pin, int PinState)\","
            " \"filterText\":\"HAL_GPIO_WritePin\",\"insertText\":\"HAL_GPIO_WritePin\",\"kind\":3},"
            "{\"label\":\" push_back(int x)\",\"filterText\":\"push_back\",\"kind\":2},"
            "{\"label\":\" MyClass(int v)\",\"filterText\":\"MyClass\",\"kind\":4},"
            "{\"label\":\" SET_BIT(REG, BIT)\",\"filterText\":\"SET_BIT\",\"kind\":1},"
            "{\"label\":\" GPIO_PIN_0\",\"filterText\":\"GPIO_PIN_0\",\"kind\":1},"
            "{\"label\":\" MODER\",\"filterText\":\"MODER\",\"kind\":5},"
            "{\"label\":\" GPIO_TypeDef\",\"filterText\":\"GPIO_TypeDef\",\"kind\":22},"
            "{\"label\":\" return\",\"filterText\":\"return\",\"kind\":14}"
            "]}";
        if (!fk::JsonValue::Parse(sampleJson, lspResp)) {
            std::printf("FAIL: Failed to parse sample completion JSON\n");
            return 1;
        }
        auto callables = fk::ExtractCallableCompletionSymbols(lspResp);
        if (callables.count("HAL_GPIO_WritePin") != 1 ||
            callables.count("push_back") != 1 ||
            callables.count("MyClass") != 1 ||
            callables.count("SET_BIT") != 1) {
            std::printf("FAIL: Missing expected callable symbols\n");
            return 1;
        }
        if (callables.count("GPIO_PIN_0") != 0 ||
            callables.count("MODER") != 0 ||
            callables.count("GPIO_TypeDef") != 0 ||
            callables.count("return") != 0) {
            std::printf("FAIL: Non-callable symbol falsely marked callable\n");
            return 1;
        }

        // Positive cases: insert () and put caret inside
        if (!fk::ShouldInsertFunctionParens("    HAL_GPIO_WritePin", 21, "HAL_GPIO_WritePin") ||
            !fk::ShouldInsertFunctionParens("    HAL_GPIO_WritePin\r\n", 21, "HAL_GPIO_WritePin") ||
            !fk::ShouldInsertFunctionParens("    HAL_GPIO_WritePin;", 21, "HAL_GPIO_WritePin") ||
            !fk::ShouldInsertFunctionParens("    foo(HAL_GPIO_WritePin)", 25, "HAL_GPIO_WritePin") ||
            !fk::ShouldInsertFunctionParens("    obj.push_back", 17, "push_back") ||
            !fk::ShouldInsertFunctionParens("    ptr->push_back", 18, "push_back") ||
            !fk::ShouldInsertFunctionParens("    ns::func", 12, "func") ||
            !fk::ShouldInsertFunctionParens("    func + (a + b)", 8, "func")) {
            std::printf("FAIL: ShouldInsertFunctionParens rejected a valid function call site\n");
            return 1;
        }

        // Negative cases: avoid duplicate '(', fill-up chars, mid-identifier, preprocessor
        if (fk::ShouldInsertFunctionParens("    HAL_GPIO_WritePin(gpio, pin)", 21, "HAL_GPIO_WritePin") ||
            fk::ShouldInsertFunctionParens("    HAL_GPIO_WritePin  (gpio, pin)", 21, "HAL_GPIO_WritePin") ||
            fk::ShouldInsertFunctionParens("    HAL_GPIO_WritePin(", 22, "HAL_GPIO_WritePin") ||
            fk::ShouldInsertFunctionParens("    HAL_GPIO_WritePin;", 22, "HAL_GPIO_WritePin") ||
            fk::ShouldInsertFunctionParens("    HAL_GPIO_WritePinEx", 21, "HAL_GPIO_WritePin") ||
            fk::ShouldInsertFunctionParens("    my_HAL_GPIO_WritePin", 24, "HAL_GPIO_WritePin") ||
            fk::ShouldInsertFunctionParens("  #ifdef SET_BIT", 16, "SET_BIT")) {
            std::printf("FAIL: ShouldInsertFunctionParens allowed an invalid insertion site\n");
            return 1;
        }

        std::printf("[PASS] Callable completion detection & auto function '()' guards!\n");
    }

    // --- TEST 11: End-to-end Win32 WH_CALLWNDPROCRET + WH_GETMESSAGE Scintilla AutoC hook ---
    {
        struct MockSciState {
            std::string buf;
            std::string selected;
            std::string popupList;
            bool active = false;
            LRESULT caretPos = 0;
            LRESULT targetStart = 0;
            LRESULT targetEnd = 0;
            int popups = 0;
            int beginUndoCount = 0;
            int endUndoCount = 0;
        };
        static MockSciState* g_mockSci = nullptr;

        auto mockSciProc = [](HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam) -> LRESULT {
            MockSciState* st = g_mockSci;
            if (!st) return DefWindowProcW(hwnd, msg, wParam, lParam);
            switch (msg) {
                case 2008: return st->caretPos; // SCI_GETCURRENTPOS
                case 2010: return 11;           // SCI_GETSTYLEAT -> SCE_C_IDENTIFIER
                case 2078: ++st->beginUndoCount; return 0; // SCI_BEGINUNDOACTION
                case 2079: ++st->endUndoCount; return 0;   // SCI_ENDUNDOACTION
                case 2100:                      // SCI_AUTOCSHOW
                    ++st->popups;
                    st->popupList = reinterpret_cast<const char*>(lParam);
                    return 0;
                case 2101: st->active = false; return 0; // SCI_AUTOCCANCEL
                case 2102: return st->active;   // SCI_AUTOCACTIVE
                case 2610:                      // SCI_AUTOCGETCURRENTTEXT
                    if (lParam) std::memcpy(reinterpret_cast<char*>(lParam), st->selected.c_str(), st->selected.size() + 1);
                    return static_cast<LRESULT>(st->selected.size());
                case 2140: return 0;            // SCI_GETREADONLY
                case 2143: return st->caretPos; // SCI_GETSELECTIONSTART
                case 2145: return st->caretPos; // SCI_GETSELECTIONEND
                case 2153: {                    // SCI_GETLINE
                    if (lParam == 0) return static_cast<LRESULT>(st->buf.size());
                    std::memcpy(reinterpret_cast<char*>(lParam), st->buf.data(), st->buf.size());
                    return static_cast<LRESULT>(st->buf.size());
                }
                case 2160: st->caretPos = static_cast<LRESULT>(wParam); return 0; // SCI_SETSEL
                case 2166: return 0;            // SCI_LINEFROMPOSITION
                case 2167: return 0;            // SCI_POSITIONFROMLINE
                case 2182:                      // SCI_GETTEXT
                    if (wParam <= st->buf.size()) return 0;
                    std::memcpy(reinterpret_cast<char*>(lParam), st->buf.c_str(), st->buf.size() + 1);
                    return static_cast<LRESULT>(st->buf.size());
                case 2183: return static_cast<LRESULT>(st->buf.size()); // SCI_GETTEXTLENGTH
                case 2190: st->targetStart = static_cast<LRESULT>(wParam); return 0; // SCI_SETTARGETSTART
                case 2192: st->targetEnd = static_cast<LRESULT>(wParam); return 0;   // SCI_SETTARGETEND
                case 2194: {                    // SCI_REPLACETARGET
                    const char* rep = reinterpret_cast<const char*>(lParam);
                    size_t len = static_cast<size_t>(wParam);
                    size_t s = static_cast<size_t>(st->targetStart);
                    size_t e = static_cast<size_t>(st->targetEnd);
                    st->buf.replace(s, e - s, rep, len);
                    return static_cast<LRESULT>(len);
                }
                case 4002: return 3;            // SCI_GETLEXER -> SCLEX_CPP
                default: return DefWindowProcW(hwnd, msg, wParam, lParam);
            }
        };

        HINSTANCE hInst = GetModuleHandleW(nullptr);
        WNDCLASSW parentCls{};
        parentCls.lpfnWndProc = DefWindowProcW;
        parentCls.hInstance = hInst;
        parentCls.lpszClassName = L"FastKeil_MockParent_Test";
        RegisterClassW(&parentCls);

        WNDCLASSW sciCls{};
        sciCls.lpfnWndProc = mockSciProc;
        sciCls.hInstance = hInst;
        sciCls.lpszClassName = L"Scintilla";
        RegisterClassW(&sciCls);

        HWND parentHwnd = CreateWindowExW(0, parentCls.lpszClassName, L"", WS_OVERLAPPEDWINDOW,
                                          0, 0, 100, 100, nullptr, nullptr, hInst, nullptr);
        HWND sciHwnd = CreateWindowExW(0, L"Scintilla", L"", WS_CHILD,
                                       0, 0, 100, 100, parentHwnd, nullptr, hInst, nullptr);
        if (!parentHwnd || !sciHwnd) {
            std::printf("FAIL: Could not create mock Scintilla windows\n");
            return 1;
        }

        MockSciState st;
        g_mockSci = &st;

        fk::EditorAssist::Instance().InstallOnCurrentThread();
        auto& snippets = fk::EditorAssist::Instance();
        if (!snippets.SnippetCandidates("gpio->for", 9).empty() ||
            !snippets.SnippetCandidates("#define for", 11).empty() ||
            !snippets.SnippetCandidates("  for(x)", 5).empty() ||
            !snippets.SnippetCandidates("  for", 5).contains("fori")) {
            std::printf("FAIL: snippet candidate context filter\n");
            return 1;
        }
        fk::EditorAssist::Instance().UpdateCallableCompletions(sciHwnd, { "HAL_GPIO_WritePin" });

        auto pumpMessages = []() {
            MSG msg{};
            while (PeekMessageA(&msg, nullptr, 0, 0, PM_REMOVE)) {
                TranslateMessage(&msg);
                DispatchMessageA(&msg);
            }
        };

        auto fireAutoC = [&](const char* sym, int ch) {
            fk::sci::ScNotificationHeader scn{};
            scn.nmhdr.hwndFrom = sciHwnd;
            scn.nmhdr.idFrom = 1;
            scn.nmhdr.code = fk::sci::kScnAutoCSelection;
            scn.position = 4;
            scn.ch = ch;
            scn.text = sym;
            SendMessageA(parentHwnd, WM_NOTIFY, 1, reinterpret_cast<LPARAM>(&scn));
            pumpMessages();
        };

        // 1. Callable completion via Enter/Tab -> inserts "()" and places caret between '(' and ')'
        st.buf = "    HAL_GPIO_WritePin";
        st.caretPos = 21;
        fireAutoC("HAL_GPIO_WritePin", 0);
        if (st.buf != "    HAL_GPIO_WritePin()" || st.caretPos != 22 ||
            st.beginUndoCount != 1 || st.endUndoCount != 1) {
            std::printf("FAIL: Mock Scintilla function completion got buf='%s' caret=%ld undo=(%d,%d)\n",
                        st.buf.c_str(), static_cast<long>(st.caretPos), st.beginUndoCount, st.endUndoCount);
            return 1;
        }

        // 2. Non-callable completion -> no "()"
        st.buf = "    gpio->MODER";
        st.caretPos = 15;
        fireAutoC("MODER", 0);
        if (st.buf != "    gpio->MODER" || st.caretPos != 15) {
            std::printf("FAIL: Non-callable completion modified buffer: '%s'\n", st.buf.c_str());
            return 1;
        }

        // 3. Fill-up '(' completion -> no duplicate "()"
        st.buf = "    HAL_GPIO_WritePin(";
        st.caretPos = 22;
        fireAutoC("HAL_GPIO_WritePin", '(');
        if (st.buf != "    HAL_GPIO_WritePin(" || st.caretPos != 22) {
            std::printf("FAIL: Fill-up '(' completion modified buffer: '%s'\n", st.buf.c_str());
            return 1;
        }

        // 4. Existing '(' after caret -> no duplicate "()"
        st.buf = "    HAL_GPIO_WritePin(gpio, pin)";
        st.caretPos = 21;
        fireAutoC("HAL_GPIO_WritePin", 0);
        if (st.buf != "    HAL_GPIO_WritePin(gpio, pin)" || st.caretPos != 21) {
            std::printf("FAIL: Existing '(' completion modified buffer: '%s'\n", st.buf.c_str());
            return 1;
        }

        // 5. A queued UI message must still match the document, prefix and generation.
        SetFocus(sciHwnd);
        st.buf = "HAL";
        st.caretPos = 3;
        auto& assist = fk::EditorAssist::Instance();
        std::stop_source stale;
        assist.PostDirectPopup(sciHwnd, 0, 3, "HAL", "HAL_Init", stale.get_token());
        stale.request_stop();
        pumpMessages();
        assist.PostDirectPopup(sciHwnd, 0, 3, "ABC", "ABC_Init", {});
        pumpMessages();
        assist.PostDirectPopup(sciHwnd, 1, 3, "HAL", "HAL_Init", {});
        pumpMessages();
        if (st.popups != 0) {
            std::printf("FAIL: stale popup was shown\n");
            return 1;
        }
        assist.PostDirectPopup(sciHwnd, 0, 3, "HAL", "HAL_Init", {});
        pumpMessages();
        if (st.popups != 1) {
            std::printf("FAIL: current popup was suppressed\n");
            return 1;
        }
        std::printf("[PASS] Popup checks document, cancellation and typed prefix\n");
        // Leave the DLL's own hook in charge of the retrigger timer.
        assist.Uninstall();

        // Drive the DLL's Tab hook after changing the file, without restarting the bridge.
        auto pressTab = [&](const char* text) {
            st.buf = text;
            st.caretPos = static_cast<LRESULT>(st.buf.size());
            PostMessageA(sciHwnd, WM_KEYDOWN, VK_TAB, 1);
            pumpMessages();
        };
        if (GetFileAttributesW(snippetsPath.c_str()) == INVALID_FILE_ATTRIBUTES) {
            std::printf("FAIL: missing starter snippets.json\n");
            return 1;
        }
        SetWindowTextW(parentHwnd, L"D:\\src\\my_hal.h *");
        pressTab("cmix");
        if (!st.buf.starts_with("#ifndef MY_HAL_H\r\n#define MY_HAL_H\r\n\r\n") ||
            st.buf.find("extern \"C\" {") == std::string::npos || st.buf.find("$0") != std::string::npos) {
            std::printf("FAIL: starter header snippet expansion: '%s'\n", st.buf.c_str());
            return 1;
        }
        pressTab("doxyd");
        if (st.buf.find("@file    my_hal.h") == std::string::npos || st.buf.find("${") != std::string::npos ||
            st.buf.find("@brief   \r\n") + 9 != static_cast<size_t>(st.caretPos)) {
            std::printf("FAIL: starter file snippet variables: '%s'\n", st.buf.c_str());
            return 1;
        }
        SetWindowTextW(parentHwnd, L"");
        WriteFileBytesW(snippetsPath, R"({"Task":{"prefix":"task","body":["run($0);"]}})");
        st.active = true;
        st.selected = "taskYIELD";
        pressTab("  task");
        if (st.buf != "  run();" || st.caretPos != 6 || st.active) {
            std::printf("FAIL: exact custom trigger lost to the completion list\n");
            return 1;
        }
        WriteFileBytesW(snippetsPath, R"({"Task":)");
        pressTab("task");
        if (st.buf != "run();") {
            std::printf("FAIL: incomplete JSON invalidated working templates\n");
            return 1;
        }
        WriteFileBytesW(snippetsPath, R"({"If":{"prefix":"if","body":["if (ready) {","    $0","}"]}})");
        pressTab("  if");
        if (st.buf != "  if (ready) {\r\n      \r\n  }" || st.caretPos != 22) {
            std::printf("FAIL: snippet override reload, buf='%s' caret=%ld\n", st.buf.c_str(), st.caretPos);
            return 1;
        }
        WriteFileBytesW(snippetsPath, "{}");
        pressTab("if");
        if (st.buf != "if" || !snippets.SnippetCandidates("for", 3).empty()) {
            std::printf("FAIL: a removed snippet still expands or appears in candidates\n");
            return 1;
        }
        WriteFileBytesW(snippetsPath, defaultJson);
        pressTab("if");
        if (st.buf != "if () {\r\n    \r\n}" || st.caretPos != 4) {
            std::printf("FAIL: restoring snippets.json did not restore the default template\n");
            return 1;
        }
        if (!DeleteFileW(snippetsPath.c_str())) return 1;
        pressTab("while");
        if (st.buf != "while") {
            std::printf("FAIL: missing snippets.json must not fall back to hardcoded templates\n");
            return 1;
        }
        std::printf("[PASS] Tab hook reloads snippets.json, prioritizes exact triggers and restores defaults\n");

        // The focused buffer has an unsaved function and a newer prefix than UV4's snapshot.
        st.buf = "static _Bool Sewrvo_SpinTo(float rad) { return rad > 0; } void run(void) {\t\tSew";
        st.caretPos = static_cast<LRESULT>(st.buf.size());
        auto* live = pCreateTU(1, mainPathAcp.c_str(), prjPathAcp.c_str());
        live->callback = MockUvCallback;
        live->line = live->caretLine = 1;
        live->column = static_cast<uint32_t>(st.caretPos - 2);
        live->caretCol = live->column + 3;
        live->defines = ac5Defines.c_str();
        live->extraFlags = "--c99";
        prevCc = g_ccCount.load();
        pGetCC(mainPathAcp.c_str(), &unsaved);
        {
            std::unique_lock<std::mutex> lk(g_cbMu);
            if (!g_cbCv.wait_for(lk, std::chrono::seconds(5), [&] { return g_ccCount.load() > prevCc; }) ||
                g_lastCompletion.find("Sewrvo_SpinTo?1") == std::string::npos) {
                std::printf("FAIL: live Sew prefix did not complete the unsaved function\n");
                return 1;
            }
        }

        // An unrelated open list must not suppress a fresh query. Keep a matching selection.
        st.active = true;
        auto typeChar = [&](WPARAM ch, DWORD timeoutMs) {
            const int before = st.popups;
            const auto deadline = GetTickCount64() + timeoutMs;
            PostMessageA(sciHwnd, WM_CHAR, ch, 0);
            do {
                pumpMessages();
                if (st.popups != before) return true;
                Sleep(5);
            } while (GetTickCount64() < deadline);
            return false;
        };
        st.selected = "SERVO_MAX_DUTY";
        if (!typeChar('w', 3000) || st.popupList != "Sewrvo_SpinTo?1") {
            std::printf("FAIL: stale completion list blocked the new prefix\n");
            return 1;
        }
        st.selected = "Sewrvo_SpinTo";
        if (typeChar('w', 300)) {
            std::printf("FAIL: matching selection needlessly retriggered\n");
            return 1;
        }
        std::printf("[PASS] Live AC5 function completion and stale popup refresh\n");

        WriteFileBytesW(snippetsPath, R"({
            "Init":{"prefix":"ztask_init","body":["init($0);"]},
            "Other":{"prefix":"other_task","body":"skip();"}
        })");
        st.active = false;
        st.buf = "  zt";
        st.caretPos = 4;
        if (!typeChar('t', 3000) || (" " + st.popupList + " ").find(" ztask_init ") == std::string::npos ||
            st.popupList.find("other_task") != std::string::npos) {
            std::printf("FAIL: direct short-prefix snippet popup: '%s'\n", st.popupList.c_str());
            return 1;
        }
        st.active = true;
        st.selected = "ztask_init";
        pressTab("  zt");
        if (st.buf != "  init();" || st.caretPos != 7 || st.active) {
            std::printf("FAIL: Tab did not expand the selected snippet\n");
            return 1;
        }
        std::printf("[PASS] Short prefix -> direct snippet popup -> Tab expansion\n");

        g_mockSci = nullptr;
        DestroyWindow(sciHwnd);
        DestroyWindow(parentHwnd);
        UnregisterClassW(L"Scintilla", hInst);
        UnregisterClassW(parentCls.lpszClassName, hInst);

        std::printf("[PASS] End-to-end Win32 Scintilla AutoC hook inserts '()' and centers caret!\n");
    }

    // --- TEST 12: C/C++ control-flow keywords (if/while/for/switch) appear in real clangd completion ---
    {
        auto queryKeyword = [&](const char* prefix, const char* expectedToken) -> bool {
            std::string kwCode =
                "#include \"my_hal.h\"\n"
                "void test_func(GPIO_TypeDef* gpio) {\n"
                "    " + std::string(prefix) + "\n"
                "}\n";
            std::vector<fk::abi::v543::UvUnsavedFile> unsavedKw = {
                { mainPathAcp.c_str(), kwCode.data(), static_cast<uint32_t>(kwCode.size()), 0, {} }
            };
            fk::abi::v543::TUData* kwTu = pCreateTU(1, mainPathAcp.c_str(), prjPathAcp.c_str());
            kwTu->callback = MockUvCallback;
            kwTu->line = 3;
            kwTu->column = 5;
            kwTu->caretLine = 3;
            kwTu->caretCol = static_cast<uint32_t>(5 + std::strlen(prefix));
            kwTu->listSeparator = ' ';
            kwTu->triggerChar = 0;
            kwTu->defines = defPacked.c_str();
            kwTu->includePaths = incPacked.c_str();

            int prev = g_ccCount.load();
            pGetCC(mainPathAcp.c_str(), &unsavedKw);
            {
                std::unique_lock<std::mutex> lk(g_cbMu);
                if (!g_cbCv.wait_for(lk, std::chrono::seconds(5), [&] { return g_ccCount.load() > prev; })) {
                    std::printf("FAIL: Timed out waiting for keyword completion '%s'\n", prefix);
                    return false;
                }
            }
            // Verify expectedToken appears as an exact space-delimited token (no '?1' or snippet noise)
            std::string padded = " " + g_lastCompletion + " ";
            std::string needle = std::string(" ") + expectedToken + " ";
            if (padded.find(needle) == std::string::npos) {
                std::printf("FAIL: Keyword completion for '%s' missing '%s', got '%s'\n",
                            prefix, expectedToken, g_lastCompletion.c_str());
                return false;
            }
            return true;
        };

        if (!queryKeyword("zta", "ztask_init") || g_lastCompletion.find("other_task") != std::string::npos ||
            !queryKeyword("for", "for") || g_lastCompletion.find("fori") != std::string::npos) {
            std::printf("FAIL: removed fori template survived a configuration change\n");
            return 1;
        }
        WriteFileBytesW(snippetsPath, defaultJson);
        if (!queryKeyword("for", "fori") || g_lastCompletion.find("ztask_init") != std::string::npos ||
            !queryKeyword("swi", "switch") ||
            !queryKeyword("whi", "while") ||
            !queryKeyword("for", "for") ||
            !queryKeyword("if", "if")) {
            return 1;
        }
        if (!DeleteFileW(snippetsPath.c_str())) return 1;
        std::printf("[PASS] User and default JSON snippets included in Keil completion results\n");
    }

    // --- TEST 13: project change must replace clangd's command-line CDB ---
    auto closeProject = reinterpret_cast<RemoveFn>(GetProcAddress(dll, "closePrj"));
    if (!closeProject) return 1;
    auto expectSyntax = [&](const char* project, const char* defs, std::string code, bool reparse,
                            const char* error) {
        auto tu = pCreateTU(7, mainPathAcp.c_str(), project);
        if (!tu) return false;
        tu->callback = MockUvCallback;
        tu->defines = defs;
        tu->includePaths = incPacked.c_str();
        tu->needReparse = reparse;
        std::vector<fk::abi::v543::UvUnsavedFile> files = {
            {mainPathAcp.c_str(), code.data(), static_cast<uint32_t>(code.size()), 0, {}}
        };
        int before = g_synCount.load();
        pCheckSyntax(mainPathAcp.c_str(), &files);
        std::unique_lock lk(g_cbMu);
        bool ready = g_cbCv.wait_for(lk, std::chrono::seconds(8), [&] { return g_synCount > before; });
        bool correct = error ? g_firstDiagMsg.find(error) != std::string::npos : !g_lastDiagCount;
        if (!ready || tu->hasError || !correct) {
            std::printf("FAIL: syntax ready=%d failed=%d diag='%s'\n", ready, tu->hasError, g_firstDiagMsg.c_str());
            return false;
        }
        return true;
    };
    const auto projectB = fk::WideToAcp(rootW + L"\\projectB.uvprojx");
    const auto defsB = PackHex({"BOARD_B"});
    if (!expectSyntax(projectB.c_str(), defsB.c_str(),
                      "#if !defined(BOARD_B) || defined(STM32F407xx)\n#error Missing_B\n#endif\n", false, nullptr) ||
        !expectSyntax(prjPathAcp.c_str(), defPacked.c_str(),
                      "#if !defined(STM32F407xx) || defined(BOARD_B)\n#error Missing_A\n#endif\n", false, nullptr))
        return 1;
    std::printf("[PASS] Real clangd project A -> B -> A macro isolation\n");

    // --- TEST 14: forced reparse must pick up header edits with identical main buffer ---
    const std::string sameMain = "#include \"my_hal.h\"\nint answer = FROM_HEADER;\n";
    WriteFileBytesW(headerPathW, "#define FROM_HEADER missing_before_reparse\n");
    if (!expectSyntax(prjPathAcp.c_str(), defPacked.c_str(), sameMain, true, "missing_before_reparse")) return 1;
    WriteFileBytesW(headerPathW, "#define FROM_HEADER 123\n");
    if (!expectSyntax(prjPathAcp.c_str(), defPacked.c_str(), sameMain, true, nullptr)) return 1;
    std::printf("[PASS] needReparse picks up changed header\n");

    // --- TEST 15: remove/reopen must not publish the previous document's diagnostic ---
    if (!expectSyntax(prjPathAcp.c_str(), defPacked.c_str(), "int x = unknown_symbol_123;\n", false, "unknown_symbol_123")) return 1;
    pRemove(mainPathAcp.c_str());
    if (!expectSyntax(prjPathAcp.c_str(), defPacked.c_str(), "int fixed;\n", false, nullptr)) return 1;
    closeProject(prjPathAcp.c_str());
    if (pGetCC(mainPathAcp.c_str(), &unsaved) != nullptr) return 1;
    const auto defsNew = PackHex({"AFTER_CLOSE"});
    if (!expectSyntax(prjPathAcp.c_str(), defsNew.c_str(),
                      "#ifndef AFTER_CLOSE\n#error old_project\n#endif\n", false, nullptr)) return 1;
    std::printf("[PASS] Remove / closePrj / reopen discard previous diagnostics and flags\n");

    // --- Clean teardown ---
    pRemove(mainPathAcp.c_str());
    pInitDll(2, nullptr, nullptr, nullptr);
    FreeLibrary(dll);

    // Cleanup temp test files
    DeleteFileW(mainPathW.c_str());
    DeleteFileW(headerPathW.c_str());
    RemoveDirectoryW(srcDirW.c_str());
    RemoveDirectoryW(incDirW.c_str());
    RemoveDirectoryW(rootW.c_str());

    std::printf("\nALL TESTS PASSED!\n");
    return 0;
}
