#include "clangd_client.h"
#include "config.h"
#include "encoding.h"
#include "keil_abi.h"
#include "snippet_expander.h"

#include <windows.h>
#include <algorithm>
#include <atomic>
#include <cctype>
#include <chrono>
#include <condition_variable>
#include <cstring>
#include <deque>
#include <map>
#include <memory>
#include <mutex>
#include <set>
#include <string>
#include <thread>
#include <vector>

namespace fk {

namespace {

HMODULE g_selfModule = nullptr;

struct UnsavedCopy {
    std::wstring pathW;
    std::string uri;
    std::string rawBytes;
    bool padTrailing = false;
};

struct TUObject {
    TUData data;
    std::vector<void*> deps; // pointed to by data.pDepsVector
    std::wstring canonKeyW;
    std::string uri;
    std::string lastRawBuffer;
    bool lastBufferWasAcp = false;
    bool isSyntax = false;

    // Cached compiler args from latest GetCodeCompletion/CheckSyntax for smart auto-retrigger
    std::wstring cachedFilePathW;
    std::wstring cachedPrjPathW;
    uint32_t cachedCompilerFlags = 0;
    std::string cachedDefines;
    std::string cachedIncludePaths;
    std::string cachedPreIncludes;
    std::string cachedExtraFlags;
    bool hasCachedArgs = false;

    TUObject() {
        data.hMutex = CreateMutexW(nullptr, FALSE, nullptr);
        data.pDepsVector = &deps;
    }
    ~TUObject() {
        if (data.hMutex) {
            CloseHandle(data.hMutex);
            data.hMutex = nullptr;
        }
    }
};

struct CompletionTask {
    std::shared_ptr<TUObject> tu;
    std::wstring filePathW;
    std::wstring prjPathW;
    std::string uri;
    uint32_t line = 0;
    uint32_t column = 0;
    uint32_t caretLine = 0;
    uint32_t caretCol = 0;
    int32_t actionKind = 0;
    char triggerChar = 0;
    char listSeparator = ' ';
    uint32_t compilerFlags = 0;
    std::string defines;
    std::string includePaths;
    std::string preIncludes;
    std::string extraFlags;
    std::string currentWord;
    std::string typedPrefix;
    bool injectedPrefix = false;
    bool isDirectPopup = false;
    HWND targetHwnd = nullptr;
    LRESULT expectedPos = 0;
    std::vector<UnsavedCopy> unsaved;
    std::shared_ptr<std::atomic<bool>> doneFlag;
};

struct SyntaxTask {
    std::shared_ptr<TUObject> tu;
    std::wstring filePathW;
    std::wstring prjPathW;
    std::string uri;
    uint32_t compilerFlags = 0;
    std::string defines;
    std::string includePaths;
    std::string preIncludes;
    std::string extraFlags;
    bool needReparse = false;
    std::vector<UnsavedCopy> unsaved;
};

static std::string LanguageIdForPath(const std::wstring& pathW, uint32_t compilerFlags) {
    if (compilerFlags & 0x2) return "cpp";
    size_t dot = pathW.find_last_of(L'.');
    if (dot != std::wstring::npos) {
        std::wstring ext = pathW.substr(dot);
        for (wchar_t& c : ext) c = static_cast<wchar_t>(towlower(c));
        if (ext == L".cpp" || ext == L".cc" || ext == L".cxx" || ext == L".hpp" || ext == L".hh" || ext == L".hxx") {
            return "cpp";
        }
    }
    return "c";
}

// Extract clean completion identifier from LSP CompletionItem and map icon suffix (?0 / ?1 / "")
static std::string FormatCompletionItem(const JsonValue& item) {
    std::string text;
    if (const JsonValue* ft = item.Get("filterText"); ft && ft->IsString() && !ft->AsString().empty()) {
        text = ft->AsString();
    } else if (const JsonValue* it = item.Get("insertText"); it && it->IsString() && !it->AsString().empty()) {
        text = it->AsString();
    } else if (const JsonValue* lb = item.Get("label"); lb && lb->IsString()) {
        text = lb->AsString();
    }

    // Strip leading space / bullet clangd puts for auto-include completions
    while (!text.empty() && (text.front() == ' ' || static_cast<unsigned char>(text.front()) > 0x7F)) {
        text.erase(0, 1);
    }
    // Truncate at '(' or '<' or ' ' if label contained signature suffix
    size_t cut = text.find_first_of("(< \t\r\n");
    if (cut != std::string::npos) text.resize(cut);
    if (text.empty()) return {};

    // Reject items containing whitespace or invalid separators
    int kind = static_cast<int>(item.Get("kind") ? item.Get("kind")->AsInt(0) : 0);
    const char* suffix = "";
    switch (kind) {
        case 2:  // Method
        case 3:  // Function
        case 4:  // Constructor
            suffix = "?1";
            break;
        case 5:  // Field
        case 6:  // Variable
        case 7:  // Class
        case 8:  // Interface
        case 9:  // Module
        case 10: // Property
        case 13: // Enum
        case 20: // EnumMember
        case 21: // Constant
        case 22: // Struct
        case 25: // TypeParameter
            suffix = "?0";
            break;
        default:
            suffix = "";
            break;
    }
    return text + suffix;
}

static bool DetectPointerArrowFixit(const JsonValue& itemsArr) {
    if (!itemsArr.IsArray()) return false;
    for (const auto& item : itemsArr.arrVal) {
        const JsonValue* edits = item.Get("additionalTextEdits");
        if (edits && edits->IsArray()) {
            for (const auto& ed : edits->arrVal) {
                if (const JsonValue* nt = ed.Get("newText"); nt && nt->IsString() && nt->AsString() == "->") {
                    return true;
                }
            }
        }
    }
    return false;
}

class BridgeManager {
public:
    static BridgeManager& Instance() {
        static BridgeManager inst;
        return inst;
    }

    void Init(int mode) {
        std::lock_guard<std::mutex> lk(stateMu_);
        if (mode == 2) {
            ShutdownLocked();
            return;
        }
        if (initialized_) return;

        ConfigManager::Instance().Initialize(g_selfModule);
        SnippetExpander::Instance().SetDirectCompletionCallbacks(
            [this]() { return hasAnyTu_.load(); },
            [this](DirectCompletionRequest&& req) { ScheduleDirectScintillaCompletion(std::move(req)); });
        SnippetExpander::Instance().InstallOnCurrentThread();
        stopWorkers_.store(false);
        ccThread_ = std::thread(&BridgeManager::CompletionWorkerLoop, this);
        synThread_ = std::thread(&BridgeManager::SyntaxWorkerLoop, this);
        initialized_ = true;
        LogMsg(1, "BridgeManager started (mode=%d)", mode);
    }

    void Shutdown() {
        std::lock_guard<std::mutex> lk(stateMu_);
        ShutdownLocked();
    }

    TUData* CreateOrGetTU(int actionKind, const char* filePath, const char* prjPath) {
        if (!filePath || !*filePath) return nullptr;
        {
            std::lock_guard<std::mutex> lk(stateMu_);
            if (!initialized_) {
                ConfigManager::Instance().Initialize(g_selfModule);
                stopWorkers_.store(false);
                ccThread_ = std::thread(&BridgeManager::CompletionWorkerLoop, this);
                synThread_ = std::thread(&BridgeManager::SyntaxWorkerLoop, this);
                initialized_ = true;
            }
        }

        const bool isSyntax = (actionKind == 7 || actionKind == 8);
        std::wstring fileW = NormalizePathWide(AcpToWide(filePath));
        std::wstring keyW = CanonicalKeyWide(fileW);

        std::shared_ptr<TUObject> tu;
        {
            std::lock_guard<std::mutex> lk(tuMu_);
            auto& mapRef = isSyntax ? syntaxMap_ : ccMap_;
            auto it = mapRef.find(keyW);
            if (it == mapRef.end()) {
                tu = std::make_shared<TUObject>();
                tu->isSyntax = isSyntax;
                tu->canonKeyW = keyW;
                tu->uri = PathWideToFileUri(fileW);
                mapRef[keyW] = tu;
            } else {
                tu = it->second;
            }
            hasAnyTu_.store(true);
        }

        // Match original UVAC.dll 0x1001d5c0 reset behavior
        WaitForSingleObject(tu->data.hMutex, INFINITE);
        tu->data.actionKind = actionKind;
        tu->data.filePath = filePath;
        tu->data.prjPath = prjPath ? prjPath : "";
        tu->data.compilerFlags &= ~1u;
        tu->data.defines = nullptr;
        tu->data.includePaths = nullptr;
        tu->data.preIncludes = nullptr;
        tu->data.extraFlags = nullptr;
        tu->data.calltipResult.clear();
        tu->data.hasError = 0;
        ReleaseMutex(tu->data.hMutex);

        return &tu->data;
    }

    const char* ScheduleCodeCompletion(const char* filePath, const std::vector<UvUnsavedFile>* unsavedVec) {
        if (!filePath || !*filePath) return nullptr;
        std::wstring keyW = CanonicalKeyWide(AcpToWide(filePath));
        std::shared_ptr<TUObject> tu;
        {
            std::lock_guard<std::mutex> lk(tuMu_);
            auto it = ccMap_.find(keyW);
            if (it == ccMap_.end()) return nullptr;
            tu = it->second;
        }

        auto task = std::make_shared<CompletionTask>();
        task->tu = tu;
        task->doneFlag = std::make_shared<std::atomic<bool>>(false);

        WaitForSingleObject(tu->data.hMutex, INFINITE);
        // Original UVAC.dll @ 0x1001b544 copies currentWord into calltipResult before dispatch
        tu->data.calltipResult = tu->data.currentWord;

        task->filePathW = NormalizePathWide(AcpToWide(tu->data.filePath));
        task->prjPathW = tu->data.prjPath.empty() ? L"" : NormalizePathWide(AcpToWide(tu->data.prjPath));
        task->uri = PathWideToFileUri(task->filePathW);
        task->line = tu->data.line;
        task->column = tu->data.column;
        task->caretLine = tu->data.caretLine;
        task->caretCol = tu->data.caretCol;
        task->actionKind = tu->data.actionKind;
        task->triggerChar = tu->data.triggerChar;
        task->listSeparator = tu->data.listSeparator ? tu->data.listSeparator : ' ';
        task->compilerFlags = tu->data.compilerFlags;
        if (tu->data.defines) task->defines = tu->data.defines;
        if (tu->data.includePaths) task->includePaths = tu->data.includePaths;
        if (tu->data.preIncludes) task->preIncludes = tu->data.preIncludes;
        if (tu->data.extraFlags) task->extraFlags = tu->data.extraFlags;
        task->currentWord = tu->data.currentWord;
        ReleaseMutex(tu->data.hMutex);

        // Cache latest compiler flags & bind active Scintilla HWND -> file key for smart retrigger
        {
            std::lock_guard<std::mutex> lk(tuMu_);
            tu->cachedFilePathW = task->filePathW;
            tu->cachedPrjPathW = task->prjPathW;
            tu->cachedCompilerFlags = task->compilerFlags;
            tu->cachedDefines = task->defines;
            tu->cachedIncludePaths = task->includePaths;
            tu->cachedPreIncludes = task->preIncludes;
            tu->cachedExtraFlags = task->extraFlags;
            tu->hasCachedArgs = true;
            HWND focus = GetFocus();
            if (IsScintillaHwnd(focus)) {
                hwndToKey_[focus] = keyW;
            }
        }

        // Read the real typed identifier from the active Scintilla editor on the UI thread,
        // because UV4.exe truncates unsaved[0] BEFORE the identifier (padTrailing=1) for actionKind=1!
        if (task->actionKind == 1 || task->actionKind == 2) {
            task->typedPrefix = ReadTypedIdentifierFromFocusScintilla();
        }

        SnapshotUnsaved(unsavedVec, task->unsaved);

        // If UV4 truncated the target buffer at wordStart (padTrailing=1) and we captured the
        // typed prefix (e.g. "HAL" or "HAL_G"), restore it at the end of the truncated buffer
        // so clangd filters in native C++ (~10-35 ms) instead of dumping 14,500+ empty-prefix items!
        if (!task->typedPrefix.empty()) {
            for (auto& u : task->unsaved) {
                if (_stricmp(u.uri.c_str(), task->uri.c_str()) == 0 && u.padTrailing) {
                    // SnapshotUnsaved appended "  " when padTrailing was set; replace it with typedPrefix
                    if (u.rawBytes.size() >= 2 &&
                        u.rawBytes[u.rawBytes.size() - 2] == ' ' &&
                        u.rawBytes[u.rawBytes.size() - 1] == ' ') {
                        u.rawBytes.resize(u.rawBytes.size() - 2);
                    }
                    u.rawBytes.append(task->typedPrefix);
                    task->injectedPrefix = true;
                    break;
                }
            }
        }

        {
            std::lock_guard<std::mutex> lk(ccQueueMu_);
            pendingCcTask_ = task; // coalesce: newer completion supersedes any unstarted one
        }
        ccQueueCv_.notify_one();

        // Mirror original 10ms wait before returning "" asynchronously
        for (int i = 0; i < 10; ++i) {
            if (task->doneFlag->load()) break;
            Sleep(1);
        }
        return "";
    }

    void ScheduleCheckSyntax(const char* filePath, const std::vector<UvUnsavedFile>* unsavedVec) {
        if (!filePath || !*filePath) return;
        std::wstring keyW = CanonicalKeyWide(AcpToWide(filePath));
        std::shared_ptr<TUObject> tu;
        {
            std::lock_guard<std::mutex> lk(tuMu_);
            auto it = syntaxMap_.find(keyW);
            if (it == syntaxMap_.end()) return;
            tu = it->second;
        }

        auto task = std::make_shared<SyntaxTask>();
        task->tu = tu;

        WaitForSingleObject(tu->data.hMutex, INFINITE);
        task->filePathW = NormalizePathWide(AcpToWide(tu->data.filePath));
        task->prjPathW = tu->data.prjPath.empty() ? L"" : NormalizePathWide(AcpToWide(tu->data.prjPath));
        task->uri = PathWideToFileUri(task->filePathW);
        task->compilerFlags = tu->data.compilerFlags;
        if (tu->data.defines) task->defines = tu->data.defines;
        if (tu->data.includePaths) task->includePaths = tu->data.includePaths;
        if (tu->data.preIncludes) task->preIncludes = tu->data.preIncludes;
        if (tu->data.extraFlags) task->extraFlags = tu->data.extraFlags;
        task->needReparse = (tu->data.needReparse != 0);
        tu->data.needReparse = 0;
        ReleaseMutex(tu->data.hMutex);

        {
            std::lock_guard<std::mutex> lk(tuMu_);
            tu->cachedFilePathW = task->filePathW;
            tu->cachedPrjPathW = task->prjPathW;
            tu->cachedCompilerFlags = task->compilerFlags;
            tu->cachedDefines = task->defines;
            tu->cachedIncludePaths = task->includePaths;
            tu->cachedPreIncludes = task->preIncludes;
            tu->cachedExtraFlags = task->extraFlags;
            tu->hasCachedArgs = true;
        }

        SnapshotUnsaved(unsavedVec, task->unsaved);

        {
            std::lock_guard<std::mutex> lk(synQueueMu_);
            pendingSynTasks_[keyW] = task; // coalesce per file
        }
        synQueueCv_.notify_one();
    }

    void RemoveFile(const char* filePath) {
        if (!filePath || !*filePath) return;
        std::wstring fileW = NormalizePathWide(AcpToWide(filePath));
        std::wstring keyW = CanonicalKeyWide(fileW);
        std::string uri = PathWideToFileUri(fileW);

        {
            std::lock_guard<std::mutex> lk(tuMu_);
            ccMap_.erase(keyW);
            syntaxMap_.erase(keyW);
            for (auto it = hwndToKey_.begin(); it != hwndToKey_.end(); ) {
                if (it->second == keyW) it = hwndToKey_.erase(it);
                else ++it;
            }
        }
        client_.CloseDocument(uri);
    }

    void ScheduleDirectScintillaCompletion(DirectCompletionRequest&& req) {
        std::shared_ptr<TUObject> tu = FindTuForHwnd(req.hwnd);
        if (!tu) return;

        auto task = std::make_shared<CompletionTask>();
        task->tu = tu;
        task->doneFlag = std::make_shared<std::atomic<bool>>(false);
        task->isDirectPopup = true;
        task->targetHwnd = req.hwnd;
        task->expectedPos = req.caretPos;
        task->line = req.line1;
        task->column = req.col1;
        task->caretLine = req.line1;
        task->caretCol = req.col1;
        task->actionKind = 1;
        task->listSeparator = req.listSeparator;
        task->typedPrefix = std::move(req.typedPrefix);

        {
            std::lock_guard<std::mutex> lk(tuMu_);
            if (!tu->hasCachedArgs) return;
            task->filePathW = tu->cachedFilePathW;
            task->prjPathW = tu->cachedPrjPathW;
            task->uri = tu->uri;
            task->compilerFlags = tu->cachedCompilerFlags;
            task->defines = tu->cachedDefines;
            task->includePaths = tu->cachedIncludePaths;
            task->preIncludes = tu->cachedPreIncludes;
            task->extraFlags = tu->cachedExtraFlags;
        }

        UnsavedCopy copy;
        copy.pathW = task->filePathW;
        copy.uri = task->uri;
        copy.rawBytes = std::move(req.rawBuffer);
        task->unsaved.push_back(std::move(copy));

        {
            std::lock_guard<std::mutex> lk(ccQueueMu_);
            pendingCcTask_ = task;
        }
        ccQueueCv_.notify_one();
    }

    void RegisterProject(const char* prjPath, const std::vector<std::string>* fileList) {
        if (!prjPath || !*prjPath) return;
        std::wstring prjW = NormalizePathWide(AcpToWide(prjPath));
        std::vector<std::wstring> filesW;
        if (fileList) {
            filesW.reserve(fileList->size());
            for (const auto& f : *fileList) {
                if (!f.empty()) filesW.push_back(NormalizePathWide(AcpToWide(f)));
            }
        }
        ConfigManager::Instance().RegisterProjectFiles(prjW, filesW);
    }

private:
    BridgeManager() = default;
    ~BridgeManager() {
        // Avoid joining threads under Windows DLL_PROCESS_DETACH loader lock
        stopWorkers_.store(true);
        SnippetExpander::Instance().DetachOnExit();
        client_.ForceTerminateOnExit();
        if (ccThread_.joinable()) ccThread_.detach();
        if (synThread_.joinable()) synThread_.detach();
    }

    void ShutdownLocked() {
        if (!initialized_) return;
        SnippetExpander::Instance().Uninstall();
        stopWorkers_.store(true);
        ccQueueCv_.notify_all();
        synQueueCv_.notify_all();
        if (ccThread_.joinable()) ccThread_.join();
        if (synThread_.joinable()) synThread_.join();
        client_.Shutdown();
        {
            std::lock_guard<std::mutex> lk(tuMu_);
            ccMap_.clear();
            syntaxMap_.clear();
            hwndToKey_.clear();
            hasAnyTu_.store(false);
        }
        initialized_ = false;
        LogMsg(1, "BridgeManager shut down cleanly.");
    }

    static void SnapshotUnsaved(const std::vector<UvUnsavedFile>* vec, std::vector<UnsavedCopy>& out) {
        if (!vec) return;
        out.reserve(vec->size());
        for (const auto& u : *vec) {
            if (!u.filename || !*u.filename) continue;
            UnsavedCopy c;
            c.pathW = NormalizePathWide(AcpToWide(u.filename));
            c.uri = PathWideToFileUri(c.pathW);
            c.padTrailing = (u.padTrailing != 0);
            if (u.contents && u.length > 0) {
                c.rawBytes.assign(u.contents, u.length);
            }
            if (c.padTrailing) {
                c.rawBytes.append("  ");
            }
            out.push_back(std::move(c));
        }
    }

    bool SyncUnsavedFiles(const std::vector<UnsavedCopy>& unsaved,
                          const std::string& targetUri,
                          const std::wstring& targetPathW,
                          uint32_t compilerFlags,
                          bool forceReopenTarget,
                          std::string& outTargetRaw,
                          bool& outTargetWasAcp,
                          int32_t& outTargetVersion) {
        std::string targetLang = LanguageIdForPath(targetPathW, compilerFlags);
        bool syncedTarget = false;
        bool targetJustOpened = false;
        outTargetVersion = 0;

        for (const auto& u : unsaved) {
            bool wasAcp = false;
            std::string utf8 = ConvertBufferToUtf8(u.rawBytes, wasAcp);
            int32_t ver = 0;
            bool justOpened = false;
            bool isTarget = (_stricmp(u.uri.c_str(), targetUri.c_str()) == 0);
            std::string lang = isTarget ? targetLang : LanguageIdForPath(u.pathW, compilerFlags);
            client_.SyncDocument(u.uri, lang, utf8, isTarget && forceReopenTarget, ver, justOpened);
            if (isTarget) {
                outTargetRaw = u.rawBytes;
                outTargetWasAcp = wasAcp;
                syncedTarget = true;
                targetJustOpened = justOpened;
                outTargetVersion = ver;
            }
        }

        if (!syncedTarget) {
            // Read from disk (Unicode-safe CreateFileW!)
            HANDLE h = CreateFileW(targetPathW.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE,
                                   nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
            if (h != INVALID_HANDLE_VALUE) {
                LARGE_INTEGER sz{};
                if (GetFileSizeEx(h, &sz) && sz.QuadPart >= 0 && sz.QuadPart <= 16 * 1024 * 1024) {
                    outTargetRaw.resize(static_cast<size_t>(sz.QuadPart));
                    DWORD rd = 0;
                    if (sz.QuadPart == 0 || ReadFile(h, outTargetRaw.data(), static_cast<DWORD>(outTargetRaw.size()), &rd, nullptr)) {
                        outTargetRaw.resize(rd);
                    }
                }
                CloseHandle(h);
            }
            std::string utf8 = ConvertBufferToUtf8(outTargetRaw, outTargetWasAcp);
            int32_t ver = 0;
            client_.SyncDocument(targetUri, targetLang, utf8, forceReopenTarget, ver, targetJustOpened);
            outTargetVersion = ver;
        }
        return targetJustOpened;
    }

    void CompletionWorkerLoop() {
        while (!stopWorkers_.load()) {
            std::shared_ptr<CompletionTask> task;
            {
                std::unique_lock<std::mutex> lk(ccQueueMu_);
                ccQueueCv_.wait(lk, [&] { return stopWorkers_.load() || pendingCcTask_ != nullptr; });
                if (stopWorkers_.load()) break;
                task = std::move(pendingCcTask_);
                pendingCcTask_.reset();
            }
            if (task) {
                RunCompletionTask(*task);
                task->doneFlag->store(true);
            }
        }
    }

    void RunCompletionTask(CompletionTask& task) {
        auto t0 = std::chrono::steady_clock::now();
        auto& cfgMgr = ConfigManager::Instance();
        auto args = cfgMgr.BuildClangdArgs(
            task.filePathW, task.prjPathW, task.compilerFlags,
            task.defines.empty() ? nullptr : task.defines.c_str(),
            task.includePaths.empty() ? nullptr : task.includePaths.c_str(),
            task.preIncludes.empty() ? nullptr : task.preIncludes.c_str(),
            task.extraFlags.empty() ? nullptr : task.extraFlags.c_str());

        bool cdbChanged = false;
        std::wstring cdbDir = cfgMgr.EnsureCompileCommandsDir(task.prjPathW, task.filePathW, args, cdbChanged);
        bool justStarted = false;
        if (!client_.EnsureStarted(cdbDir, justStarted)) {
            NotifyCompletionDone(task.tu, true);
            return;
        }
        if (cdbChanged && !justStarted) {
            client_.NotifyCompileCommandsChanged(cdbDir);
        }

        uint64_t seqBefore = client_.CurrentDiagSeq(task.uri);
        std::string rawBuf;
        bool wasAcp = false;
        int32_t docVer = 0;
        bool justOpened = SyncUnsavedFiles(task.unsaved, task.uri, task.filePathW, task.compilerFlags,
                                           cdbChanged && !justStarted, rawBuf, wasAcp, docVer);
        // On cold first open, wait briefly for clangd's initial preamble build so we get
        // full AST member completions instead of identifier-only fallback.
        if (justOpened) {
            PublishedDiagnostics warmup;
            client_.WaitForDiagnostics(task.uri, seqBefore, docVer, 2500, warmup);
        }
        uint32_t queryLine = task.line;
        uint32_t queryCol = task.column;
        if (task.injectedPrefix && !task.typedPrefix.empty()) {
            // Target buffer ends right at the end of typedPrefix on task.line
            size_t lastNl = rawBuf.rfind('\n');
            size_t lastLineStart = (lastNl == std::string::npos) ? 0 : (lastNl + 1);
            size_t lastLineLen = rawBuf.size() - lastLineStart;
            queryCol = static_cast<uint32_t>(lastLineLen + 1);
        } else if (task.actionKind == 1 && task.caretLine == task.line && task.caretCol > task.column) {
            // Non-truncated buffer: verify identifier chars exist from column..caretCol
            size_t lineStart = 0;
            uint32_t curLine = 1;
            while (curLine < task.line && lineStart < rawBuf.size()) {
                size_t nl = rawBuf.find('\n', lineStart);
                if (nl == std::string::npos) { lineStart = rawBuf.size(); break; }
                lineStart = nl + 1;
                ++curLine;
            }
            if (curLine == task.line) {
                size_t lineEnd = rawBuf.find('\n', lineStart);
                if (lineEnd == std::string::npos) lineEnd = rawBuf.size();
                if (lineEnd > lineStart && rawBuf[lineEnd - 1] == '\r') --lineEnd;
                size_t lineLen = lineEnd - lineStart;
                size_t startOff = task.column > 0 ? static_cast<size_t>(task.column - 1) : 0;
                size_t endOff = task.caretCol > 0 ? static_cast<size_t>(task.caretCol - 1) : 0;
                if (endOff > startOff && endOff <= lineLen) {
                    bool allIdent = true;
                    for (size_t i = startOff; i < endOff; ++i) {
                        unsigned char ch = static_cast<unsigned char>(rawBuf[lineStart + i]);
                        if (!(std::isalnum(ch) || ch == '_')) { allIdent = false; break; }
                    }
                    if (allIdent) {
                        queryCol = task.caretCol;
                    }
                }
            }
        }
        LspPos pos = MapKeilPosToLspUtf8(rawBuf, wasAcp, queryLine, queryCol);

        if (task.actionKind == 1 || task.actionKind == 2 || task.actionKind == 3) {
            JsonValue res;
            bool ok = client_.RequestCompletion(task.uri, pos.line, pos.character, task.triggerChar, 5000, res);

            std::vector<std::string> sortedItems;
            const JsonValue* itemsArr = nullptr;
            if (ok) {
                if (res.IsArray()) itemsArr = &res;
                else if (res.IsObject()) itemsArr = res.Get("items");
            }

            if (itemsArr && itemsArr->IsArray()) {
                sortedItems.reserve(itemsArr->arrVal.size());
                for (const auto& it : itemsArr->arrVal) {
                    std::string formatted = FormatCompletionItem(it);
                    if (!formatted.empty()) {
                        sortedItems.push_back(std::move(formatted));
                    }
                }
                std::sort(sortedItems.begin(), sortedItems.end());
                sortedItems.erase(std::unique(sortedItems.begin(), sortedItems.end()), sortedItems.end());
            }

            if (task.isDirectPopup) {
                std::vector<std::string> filtered;
                filtered.reserve(sortedItems.size());
                for (const auto& s : sortedItems) {
                    if (s.size() >= task.typedPrefix.size() &&
                        _strnicmp(s.c_str(), task.typedPrefix.c_str(), task.typedPrefix.size()) == 0) {
                        filtered.push_back(s);
                    }
                }
                bool suppress = filtered.empty();
                if (filtered.size() == 1) {
                    std::string_view bare = filtered[0];
                    size_t q = bare.find('?');
                    if (q != std::string_view::npos) bare = bare.substr(0, q);
                    if (bare == task.typedPrefix) suppress = true;
                }
                auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - t0).count();
                LogMsg(2, "DirectRetrigger prefix='%s' (%s:%u:%u) -> %zu/%zu items in %lld ms",
                       task.typedPrefix.c_str(), WideToUtf8(task.filePathW).c_str(),
                       queryLine, queryCol, filtered.size(), sortedItems.size(), static_cast<long long>(ms));
                if (!suppress) {
                    std::string directJoined;
                    size_t bytes = 0;
                    for (const auto& s : filtered) bytes += s.size() + 1;
                    directJoined.reserve(bytes);
                    for (const auto& s : filtered) {
                        if (!directJoined.empty()) directJoined.push_back(task.listSeparator);
                        directJoined.append(s);
                    }
                    SnippetExpander::Instance().PostDirectPopup(
                        task.targetHwnd, task.expectedPos, task.typedPrefix.size(), std::move(directJoined));
                }
                return;
            }

            std::string joined;
            size_t totalBytes = 0;
            for (const auto& s : sortedItems) totalBytes += s.size() + 1;
            joined.reserve(totalBytes);
            for (const auto& s : sortedItems) {
                if (!joined.empty()) joined.push_back(task.listSeparator);
                joined.append(s);
            }

            WaitForSingleObject(task.tu->data.hMutex, INFINITE);
            task.tu->data.completionList = std::move(joined);
            if (task.triggerChar == 0x05 && itemsArr) {
                if (DetectPointerArrowFixit(*itemsArr)) {
                    task.tu->data.triggerChar = '>';
                } else if (!sortedItems.empty()) {
                    task.tu->data.triggerChar = '.';
                }
            }
            task.tu->data.hasError = ok ? 0 : 1;
            ReleaseMutex(task.tu->data.hMutex);

            auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - t0).count();
            LogMsg(2, "Completion action=%d prefix='%s' inj=%d (%s:%u:%u q=%u:%u) -> %zu items in %lld ms",
                   task.actionKind, task.typedPrefix.c_str(), task.injectedPrefix ? 1 : 0,
                   WideToUtf8(task.filePathW).c_str(),
                   task.line, task.column, queryLine, queryCol,
                   sortedItems.size(), static_cast<long long>(ms));

            NotifyCompletionDone(task.tu, false);
        } else if (task.actionKind == 4 || task.actionKind == 5 || task.actionKind == 10) {
            JsonValue res;
            bool ok = client_.RequestSignatureHelp(task.uri, pos.line, pos.character, task.triggerChar, 4000, res);

            std::string calltip;
            int32_t hlStart = -1;
            int32_t hlEnd = -1;

            if (ok && res.IsObject()) {
                const JsonValue* sigs = res.Get("signatures");
                int32_t activeSig = static_cast<int32_t>(res.Get("activeSignature") ? res.Get("activeSignature")->AsInt(0) : 0);
                int32_t activeParam = static_cast<int32_t>(res.Get("activeParameter") ? res.Get("activeParameter")->AsInt(0) : 0);

                if (sigs && sigs->IsArray() && !sigs->arrVal.empty()) {
                    if (activeSig < 0 || activeSig >= static_cast<int32_t>(sigs->arrVal.size())) activeSig = 0;

                    for (size_t i = 0; i < sigs->arrVal.size(); ++i) {
                        const auto& sig = sigs->arrVal[i];
                        std::string label = sig.Get("label") ? sig.Get("label")->AsString() : "";
                        if (label.empty()) continue;

                        if (!calltip.empty()) calltip.push_back('\x01');
                        size_t sigOffset = calltip.size();
                        calltip.append(label);

                        if (static_cast<int32_t>(i) == activeSig) {
                            int32_t pIdx = activeParam;
                            if (const JsonValue* sp = sig.Get("activeParameter")) {
                                pIdx = static_cast<int32_t>(sp->AsInt(activeParam));
                            }
                            if (const JsonValue* params = sig.Get("parameters");
                                params && params->IsArray() && pIdx >= 0 && pIdx < static_cast<int32_t>(params->arrVal.size())) {
                                const auto& paramObj = params->arrVal[static_cast<size_t>(pIdx)];
                                if (const JsonValue* pl = paramObj.Get("label")) {
                                    if (pl->IsArray() && pl->arrVal.size() == 2) {
                                        hlStart = static_cast<int32_t>(sigOffset + static_cast<size_t>(pl->arrVal[0].AsInt(0)));
                                        hlEnd = static_cast<int32_t>(sigOffset + static_cast<size_t>(pl->arrVal[1].AsInt(0)));
                                    } else if (pl->IsString() && !pl->AsString().empty()) {
                                        size_t found = label.find(pl->AsString());
                                        if (found != std::string::npos) {
                                            hlStart = static_cast<int32_t>(sigOffset + found);
                                            hlEnd = static_cast<int32_t>(sigOffset + found + pl->AsString().size());
                                        }
                                    }
                                }
                            }
                        }
                    }
                }
            }

            WaitForSingleObject(task.tu->data.hMutex, INFINITE);
            task.tu->data.calltipResult = std::move(calltip);
            task.tu->data.calltipHighlightStart = hlStart;
            task.tu->data.calltipHighlightEnd = hlEnd;
            task.tu->data.hasError = ok ? 0 : 1;
            ReleaseMutex(task.tu->data.hMutex);

            auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - t0).count();
            LogMsg(2, "SignatureHelp action=%d (%s:%u:%u) -> len=%zu hl=[%d,%d] in %lld ms",
                   task.actionKind, WideToUtf8(task.filePathW).c_str(), task.line, task.column,
                   task.tu->data.calltipResult.size(), hlStart, hlEnd, static_cast<long long>(ms));

            NotifyCompletionDone(task.tu, false);
        } else {
            NotifyCompletionDone(task.tu, false);
        }
    }

    static void NotifyCompletionDone(const std::shared_ptr<TUObject>& tu, bool failed) {
        WaitForSingleObject(tu->data.hMutex, INFINITE);
        if (failed) tu->data.hasError = 1;
        UvCallbackFn cb = tu->data.callback;
        ReleaseMutex(tu->data.hMutex);
        if (cb) {
            cb(0x4c, &tu->data);
        }
    }

    void SyntaxWorkerLoop() {
        while (!stopWorkers_.load()) {
            std::shared_ptr<SyntaxTask> task;
            {
                std::unique_lock<std::mutex> lk(synQueueMu_);
                synQueueCv_.wait(lk, [&] { return stopWorkers_.load() || !pendingSynTasks_.empty(); });
                if (stopWorkers_.load()) break;
                auto it = pendingSynTasks_.begin();
                task = std::move(it->second);
                pendingSynTasks_.erase(it);
            }
            if (task) {
                RunSyntaxTask(*task);
            }
        }
    }

    void RunSyntaxTask(SyntaxTask& task) {
        auto t0 = std::chrono::steady_clock::now();
        auto& cfgMgr = ConfigManager::Instance();
        auto args = cfgMgr.BuildClangdArgs(
            task.filePathW, task.prjPathW, task.compilerFlags,
            task.defines.empty() ? nullptr : task.defines.c_str(),
            task.includePaths.empty() ? nullptr : task.includePaths.c_str(),
            task.preIncludes.empty() ? nullptr : task.preIncludes.c_str(),
            task.extraFlags.empty() ? nullptr : task.extraFlags.c_str());

        bool cdbChanged = false;
        std::wstring cdbDir = cfgMgr.EnsureCompileCommandsDir(task.prjPathW, task.filePathW, args, cdbChanged);
        bool justStarted = false;
        if (!client_.EnsureStarted(cdbDir, justStarted)) return;
        if (cdbChanged && !justStarted) {
            client_.NotifyCompileCommandsChanged(cdbDir);
        }

        uint64_t seqBefore = client_.CurrentDiagSeq(task.uri);
        std::string rawBuf;
        bool wasAcp = false;
        int32_t docVer = 0;
        SyncUnsavedFiles(task.unsaved, task.uri, task.filePathW, task.compilerFlags,
                         (cdbChanged && !justStarted), rawBuf, wasAcp, docVer);

        PublishedDiagnostics pd;
        bool gotFresh = client_.WaitForDiagnostics(task.uri, seqBefore, docVer, 4000, pd);

        std::string fileAcp = WideToAcp(task.filePathW);
        std::string fileUtf8 = WideToUtf8(task.filePathW);
        std::vector<DiagItem> diagList;

        if (gotFresh) {
            diagList.reserve(pd.items.size());
            for (const auto& d : pd.items) {
                KeilPos kp = MapLspUtf8ToKeilPos(rawBuf, wasAcp, d.startLine0, d.startChar0);
                if (cfgMgr.ShouldIgnoreDiagnostic(fileUtf8, kp.line)) continue;

                DiagItem item;
                // Map LSP severity (1=Error, 2=Warning, 3=Info, 4=Hint) -> Keil severity (1=Warning, 2=Error)
                if (d.severity == 1) item.severity = 2;
                else if (d.severity == 2) item.severity = 1;
                else continue; // skip Info/Hint noise

                item.line = static_cast<int32_t>(kp.line);
                item.column = static_cast<int32_t>(kp.column);

                std::string msg = d.message;
                if (item.severity == 1) {
                    size_t wpos = msg.rfind(" [-W");
                    if (wpos != std::string::npos && msg.back() == ']') {
                        msg.resize(wpos);
                    }
                }
                item.message = Utf8ToAcp(msg);
                item.filePath = fileAcp;
                diagList.push_back(std::move(item));
            }
        }

        UvCallbackFn cb = nullptr;
        WaitForSingleObject(task.tu->data.hMutex, INFINITE);
        task.tu->data.diagMap2 = std::move(task.tu->data.diagMap);
        task.tu->data.diagMap.clear();
        task.tu->data.skippedRanges.clear();
        if (!diagList.empty()) {
            task.tu->data.diagMap[task.tu->data.filePath] = std::move(diagList);
        }
        task.tu->data.hasError = 0;
        cb = task.tu->data.callback;
        ReleaseMutex(task.tu->data.hMutex);

        auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - t0).count();
        LogMsg(2, "CheckSyntax (%s) -> %zu diags in %lld ms",
               fileUtf8.c_str(), pd.items.size(), static_cast<long long>(ms));

        if (cb) {
            cb(0x49, &task.tu->data);
        }
    }

    std::shared_ptr<TUObject> FindTuForHwnd(HWND hwnd) {
        std::wstring title = ReadScintillaWindowTitle(hwnd);
        std::wstring titleBase = title;
        size_t sl = titleBase.find_last_of(L"\\/");
        if (sl != std::wstring::npos) titleBase = titleBase.substr(sl + 1);
        if (!titleBase.empty()) {
            CharLowerBuffW(titleBase.data(), static_cast<DWORD>(titleBase.size()));
        }

        std::lock_guard<std::mutex> lk(tuMu_);
        auto pickByKey = [&](const std::wstring& k) -> std::shared_ptr<TUObject> {
            auto it1 = ccMap_.find(k);
            if (it1 != ccMap_.end() && it1->second->hasCachedArgs) return it1->second;
            auto it2 = syntaxMap_.find(k);
            if (it2 != syntaxMap_.end() && it2->second->hasCachedArgs) return it2->second;
            return nullptr;
        };

        auto hit = hwndToKey_.find(hwnd);
        if (hit != hwndToKey_.end()) {
            if (auto found = pickByKey(hit->second)) return found;
        }

        if (!titleBase.empty()) {
            auto matchMap = [&](const std::map<std::wstring, std::shared_ptr<TUObject>>& m) -> std::shared_ptr<TUObject> {
                for (const auto& [k, obj] : m) {
                    if (!obj->hasCachedArgs) continue;
                    size_t p = k.find_last_of(L"\\/");
                    std::wstring_view base = (p == std::wstring::npos) ? std::wstring_view(k) : std::wstring_view(k).substr(p + 1);
                    if (base == titleBase) {
                        hwndToKey_[hwnd] = k;
                        return obj;
                    }
                }
                return nullptr;
            };
            if (auto found = matchMap(ccMap_)) return found;
            if (auto found = matchMap(syntaxMap_)) return found;
        }
        return nullptr;
    }

    std::mutex stateMu_;
    bool initialized_ = false;
    std::atomic<bool> stopWorkers_{ false };
    std::atomic<bool> hasAnyTu_{ false };

    ClangdClient client_;

    std::mutex tuMu_;
    std::map<std::wstring, std::shared_ptr<TUObject>> ccMap_;
    std::map<std::wstring, std::shared_ptr<TUObject>> syntaxMap_;
    std::map<HWND, std::wstring> hwndToKey_;

    std::mutex ccQueueMu_;
    std::condition_variable ccQueueCv_;
    std::shared_ptr<CompletionTask> pendingCcTask_;
    std::thread ccThread_;

    std::mutex synQueueMu_;
    std::condition_variable synQueueCv_;
    std::map<std::wstring, std::shared_ptr<SyntaxTask>> pendingSynTasks_;
    std::thread synThread_;
};

} // namespace

} // namespace fk

BOOL APIENTRY DllMain(HMODULE hModule, DWORD ulReason, LPVOID) {
    if (ulReason == DLL_PROCESS_ATTACH) {
        fk::g_selfModule = hModule;
        DisableThreadLibraryCalls(hModule);
    }
    return TRUE;
}

extern "C" {

int __cdecl InitDll(int mode, const char* /*regKey*/, const char* /*licMapPath*/, const char* /*toolVariant*/) {
    fk::BridgeManager::Instance().Init(mode);
    return 1;
}

int __cdecl FuncAvail(int featureId) {
    return (featureId == 1) ? 1 : 0;
}

fk::TUData* __cdecl CreateTransUnit(int actionKind, const char* filePath, const char* prjPath) {
    return fk::BridgeManager::Instance().CreateOrGetTU(actionKind, filePath, prjPath);
}

const char* __cdecl GetCodeCompletion(const char* filePath, const std::vector<fk::UvUnsavedFile>* unsavedFiles) {
    return fk::BridgeManager::Instance().ScheduleCodeCompletion(filePath, unsavedFiles);
}

void __cdecl CheckSyntax(const char* filePath, const std::vector<fk::UvUnsavedFile>* unsavedFiles) {
    fk::BridgeManager::Instance().ScheduleCheckSyntax(filePath, unsavedFiles);
}

void __cdecl Remove(const char* filePath) {
    fk::BridgeManager::Instance().RemoveFile(filePath);
}

void __cdecl updateDep(const char* /*filePath*/) {
    // clangd tracks header dependencies automatically via its preamble/VFS
}

void __cdecl openPrj(fk::UvCallbackFn statusCb, int /*modeFlag*/, const char* prjPath,
                     const std::vector<std::string>* fileList, bool /*forceRebuild*/) {
    fk::BridgeManager::Instance().RegisterProject(prjPath, fileList);
    if (statusCb) {
        statusCb(0x835, const_cast<char*>(""));
    }
}

void __cdecl closePrj(const char* /*prjPath*/) {
}

void __cdecl populatePrj(const char* prjPath, const std::vector<std::string>* fileList) {
    fk::BridgeManager::Instance().RegisterProject(prjPath, fileList);
}

int __cdecl createDirtyTransUnits(const char* /*prjPath*/,
                                  const std::vector<std::string>* /*dirtyFiles*/,
                                  const std::vector<fk::UvDirtyUnsaved>* /*unsavedList*/) {
    return 0;
}

void __cdecl refreshIndexer(const char* prjPath, const std::vector<std::string>* files,
                            int /*modeFlag*/, bool /*immediate*/) {
    fk::BridgeManager::Instance().RegisterProject(prjPath, files);
}

void* __cdecl getBrowseInfo(int /*kind*/, const char* /*prjPath*/, const char* /*filePath*/,
                            int /*line*/, int /*col*/, const char* /*symbolName*/) {
    // Stage 2: wire to clangd textDocument/definition & references
    return nullptr;
}

void* __cdecl getIndexCont(const char* /*prjPath*/) {
    // Stage 2: Source Browser symbol container (UV4.exe safely skips when nullptr)
    return nullptr;
}

} // extern "C"
