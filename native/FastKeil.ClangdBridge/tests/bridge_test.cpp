#include "completion_service.h"
#include "editor_assist.h"
#include "encoding.h"
#include "keil_abi.h"
#include "mini_json.h"

#include <windows.h>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <cstring>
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
    auto* data = static_cast<fk::TUData*>(param);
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

    // Enable verbose logging during test
    HMODULE dll = LoadLibraryW(L"FastKeil.ClangdBridge.dll");
    if (!dll) {
        std::printf("FAIL: LoadLibraryW(FastKeil.ClangdBridge.dll) failed (%lu)\n",
                    static_cast<unsigned long>(GetLastError()));
        return 1;
    }

    using InitDllFn = int(__cdecl*)(int, const char*, const char*, const char*);
    using FuncAvailFn = int(__cdecl*)(int);
    using CreateTransUnitFn = fk::TUData*(__cdecl*)(int, const char*, const char*);
    using GetCodeCompletionFn = const char*(__cdecl*)(const char*, const std::vector<fk::UvUnsavedFile>*);
    using CheckSyntaxFn = void(__cdecl*)(const char*, const std::vector<fk::UvUnsavedFile>*);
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
    wchar_t tmpBase[MAX_PATH]{};
    GetTempPathW(MAX_PATH, tmpBase);
    std::wstring rootW = std::wstring(tmpBase) + L"FastKeil_中文路径测试";
    std::wstring incDirW = rootW + L"\\中文头文件目录";
    std::wstring srcDirW = rootW + L"\\工程源码";
    CreateDirectoryW(rootW.c_str(), nullptr);
    CreateDirectoryW(incDirW.c_str(), nullptr);
    CreateDirectoryW(srcDirW.c_str(), nullptr);

    std::wstring headerPathW = incDirW + L"\\my_hal.h";
    std::wstring mainPathW = srcDirW + L"\\main.c";
    std::wstring prjPathW = rootW + L"\\测试工程.uvprojx";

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
    fk::TUData* ccData = pCreateTU(2, mainPathAcp.c_str(), prjPathAcp.c_str());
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

    std::vector<fk::UvUnsavedFile> unsaved = {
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
        g_cbCv.wait_for(lk, std::chrono::seconds(5), [&] { return g_ccCount.load() > prevCc; });
    }
    auto warmMs = std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - t0).count();
    std::printf("[PASS] Warm completion latency: %lld ms\n", static_cast<long long>(warmMs));

    // --- TEST 3: Function calltip / signatureHelp (actionKind = 4) ---
    std::string callUtf8 =
        "#include \"my_hal.h\"\n"
        "void test_func(GPIO_TypeDef* gpio) {\n"
        "    HAL_GPIO_WritePin(gpio, \n"
        "}\n";
    std::vector<fk::UvUnsavedFile> unsavedCall = {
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
    std::vector<fk::UvUnsavedFile> unsavedBad = {
        { mainPathAcp.c_str(), badCode.data(), static_cast<uint32_t>(badCode.size()), 0, {} }
    };
    fk::TUData* synData = pCreateTU(7, mainPathAcp.c_str(), prjPathAcp.c_str());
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

    // --- TEST 5: C/C++ Snippet Expansion ---
    {
        fk::ExpandedSnippet s;
        if (!fk::ExpandCppSnippet("if", "    ", "  ", "\r\n", s) ||
            s.text != "if () {\r\n      \r\n    }" || s.caretOffset != 4) {
            std::printf("FAIL: 'if' snippet mismatch: '%s' caret=%zu\n", s.text.c_str(), s.caretOffset);
            return 1;
        }
        if (!fk::ExpandCppSnippet("switch", "\t", "\t", "\n", s) ||
            s.text.find("switch () {\n\t\tcase :") == std::string::npos || s.caretOffset != 8) {
            std::printf("FAIL: 'switch' snippet mismatch\n");
            return 1;
        }
        if (!fk::ExpandCppSnippet("while", "  ", "  ", "\r\n", s) || s.caretOffset != 7) {
            std::printf("FAIL: 'while' snippet mismatch\n");
            return 1;
        }
        if (fk::ExpandCppSnippet("not_a_snippet", "", "    ", "\n", s)) {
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
        std::vector<fk::UvUnsavedFile> unsavedPrefix = {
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
        std::vector<fk::UvUnsavedFile> unsavedTab = {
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

    // --- TEST 8: UTF-8 BOM, UTF-16 fallback position mapping, custom snippets.ini, mini_json ---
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

        // Custom snippets.ini parsing & expansion
        auto custom = fk::ParseCustomSnippetsIni("task = void |(void *arg) {\\n\\twhile (1) {\\n\\t\\tvTaskDelay(1);\\n\\t}\\n}\n");
        fk::ExpandedSnippet es;
        if (!fk::ExpandCppSnippet("task", "  ", "  ", "\n", es, &custom) ||
            es.caretOffset != 5 || es.text.find("vTaskDelay(1);") == std::string::npos) {
            std::printf("FAIL: Custom snippets.ini expansion failed\n");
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

        std::printf("[PASS] UTF-8 BOM, UTF-16 fallback, custom snippets.ini, mini_json, and direct filter!\n");
    }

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
