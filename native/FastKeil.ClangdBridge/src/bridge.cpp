#include "clangd_client.h"
#include "completion_service.h"
#include "config.h"
#include "editor_assist.h"
#include "encoding.h"
#include "keil_abi.h"
#include "scintilla_bridge.h"
#include "syntax_service.h"

#include <windows.h>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstring>
#include <map>
#include <memory>
#include <mutex>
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

struct CachedTuArgs {
    std::wstring filePathW;
    std::wstring prjPathW;
    uint32_t compilerFlags = 0;
    std::string defines;
    std::string includePaths;
    std::string preIncludes;
    std::string extraFlags;
    bool valid = false;
};

struct TUObject {
    TUData data;
    std::vector<void*> deps; // pointed to by data.pDepsVector
    std::wstring canonKeyW;
    std::string uri;
    bool isSyntax = false;
    CachedTuArgs cachedArgs;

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
    CachedTuArgs args;
    std::string uri;
    uint32_t line = 0;
    uint32_t column = 0;
    uint32_t caretLine = 0;
    uint32_t caretCol = 0;
    int32_t actionKind = 0;
    char triggerChar = 0;
    char listSeparator = ' ';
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
    CachedTuArgs args;
    std::string uri;
    bool needReparse = false;
    std::vector<UnsavedCopy> unsaved;
};

std::string LanguageIdForPath(const std::wstring& pathW, uint32_t compilerFlags) {
    if (compilerFlags & 0x2) return "cpp";
    size_t dot = pathW.find_last_of(L'.');
    if (dot != std::wstring::npos) {
        std::wstring ext = pathW.substr(dot);
        for (wchar_t& c : ext) c = static_cast<wchar_t>(towlower(c));
        if (ext == L".cpp" || ext == L".cc" || ext == L".cxx" ||
            ext == L".hpp" || ext == L".hh" || ext == L".hxx") {
            return "cpp";
        }
    }
    return "c";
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
        EditorAssist::Instance().SetDirectCompletionCallbacks(
            [this]() { return hasAnyTu_.load(); },
            [this](DirectCompletionRequest&& req) { ScheduleDirectScintillaCompletion(std::move(req)); });
        EditorAssist::Instance().InstallOnCurrentThread();

        stopWorkers_.store(false);
        ccThread_ = std::thread(&BridgeManager::CompletionWorkerLoop, this);
        synThread_ = std::thread(&BridgeManager::SyntaxWorkerLoop, this);
        initialized_ = true;
        LogMsg(1, "BridgeManager started (mode=%d)", mode);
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
        tu->data.calltipResult = tu->data.currentWord;
        SnapshotTuArgs(tu->data, task->args);
        task->uri = PathWideToFileUri(task->args.filePathW);
        task->line = tu->data.line;
        task->column = tu->data.column;
        task->caretLine = tu->data.caretLine;
        task->caretCol = tu->data.caretCol;
        task->actionKind = tu->data.actionKind;
        task->triggerChar = tu->data.triggerChar;
        task->listSeparator = tu->data.listSeparator ? tu->data.listSeparator : ' ';
        task->currentWord = tu->data.currentWord;
        ReleaseMutex(tu->data.hMutex);

        HWND focus = GetFocus();
        const bool focusIsSci = sci::IsScintillaHwnd(focus);
        {
            std::lock_guard<std::mutex> lk(tuMu_);
            tu->cachedArgs = task->args;
            if (focusIsSci) hwndToKey_[focus] = keyW;
        }

        if (focusIsSci && (task->actionKind == 1 || task->actionKind == 2)) {
            task->typedPrefix = sci::ReadTypedIdentifierAtCaret(focus);
        }

        SnapshotUnsaved(unsavedVec, task->unsaved);

        // When UV4 truncates unsaved[0] at '.' / '>' (padTrailing=1), prefer the full live
        // Scintilla buffer on the UI thread so clangd never overwrites CheckSyntax's full AST
        // with a half-truncated buffer. Fall back to prefix injection when running headless.
        for (auto& u : task->unsaved) {
            if (_stricmp(u.uri.c_str(), task->uri.c_str()) != 0 || !u.padTrailing) continue;
            bool replacedWithFull = false;
            if (focusIsSci) {
                LRESULT caretPos = sci::GetCurrentPos(focus);
                LRESULT caretLine0 = sci::GetLineFromPos(focus, caretPos);
                LRESULT lineStart = sci::GetPosFromLine(focus, caretLine0);
                std::string fullDoc;
                if (caretPos >= 0 && lineStart >= 0 && caretPos >= lineStart &&
                    static_cast<uint32_t>(caretLine0 + 1) == task->line &&
                    sci::ReadDocument(focus, fullDoc)) {
                    u.rawBytes = std::move(fullDoc);
                    u.padTrailing = false;
                    task->column = static_cast<uint32_t>((caretPos - lineStart) + 1);
                    replacedWithFull = true;
                }
            }
            if (!replacedWithFull && !task->typedPrefix.empty()) {
                if (u.rawBytes.size() >= 2 &&
                    u.rawBytes[u.rawBytes.size() - 2] == ' ' &&
                    u.rawBytes[u.rawBytes.size() - 1] == ' ') {
                    u.rawBytes.resize(u.rawBytes.size() - 2);
                }
                u.rawBytes.append(task->typedPrefix);
                task->injectedPrefix = true;
            }
            break;
        }

        // Cancel any older in-flight LSP completion immediately for lower keystroke latency
        client_.CancelInFlightCompletion();
        {
            std::lock_guard<std::mutex> lk(ccQueueMu_);
            pendingCcTask_ = task;
        }
        ccQueueCv_.notify_one();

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
        SnapshotTuArgs(tu->data, task->args);
        task->uri = PathWideToFileUri(task->args.filePathW);
        task->needReparse = (tu->data.needReparse != 0);
        tu->data.needReparse = 0;
        ReleaseMutex(tu->data.hMutex);

        {
            std::lock_guard<std::mutex> lk(tuMu_);
            tu->cachedArgs = task->args;
        }

        SnapshotUnsaved(unsavedVec, task->unsaved);

        {
            std::lock_guard<std::mutex> lk(synQueueMu_);
            pendingSynTasks_[keyW] = task;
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
            if (!tu->cachedArgs.valid) return;
            task->args = tu->cachedArgs;
            task->uri = tu->uri;
        }

        UnsavedCopy copy;
        copy.pathW = task->args.filePathW;
        copy.uri = task->uri;
        copy.rawBytes = std::move(req.rawBuffer);
        task->unsaved.push_back(std::move(copy));

        client_.CancelInFlightCompletion();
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
        stopWorkers_.store(true);
        EditorAssist::Instance().DetachOnExit();
        client_.ForceTerminateOnExit();
        if (ccThread_.joinable()) ccThread_.detach();
        if (synThread_.joinable()) synThread_.detach();
    }

    void ShutdownLocked() {
        if (!initialized_) return;
        EditorAssist::Instance().Uninstall();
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

    static void SnapshotTuArgs(const TUData& d, CachedTuArgs& out) {
        out.filePathW = NormalizePathWide(AcpToWide(d.filePath));
        out.prjPathW = d.prjPath.empty() ? L"" : NormalizePathWide(AcpToWide(d.prjPath));
        out.compilerFlags = d.compilerFlags;
        out.defines = d.defines ? d.defines : "";
        out.includePaths = d.includePaths ? d.includePaths : "";
        out.preIncludes = d.preIncludes ? d.preIncludes : "";
        out.extraFlags = d.extraFlags ? d.extraFlags : "";
        out.valid = true;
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

    // Serialized session preparation shared by Completion and Syntax workers so cold CDB writes
    // and clangd startup cannot race or trigger duplicate didClose/didOpen preamble rebuilds.
    bool PrepareSession(const CachedTuArgs& tuArgs, bool& outForceReopen) {
        outForceReopen = false;
        std::lock_guard<std::mutex> lk(sessionMu_);
        auto& cfgMgr = ConfigManager::Instance();
        auto clangArgs = cfgMgr.BuildClangdArgs(
            tuArgs.filePathW, tuArgs.prjPathW, tuArgs.compilerFlags,
            tuArgs.defines.empty() ? nullptr : tuArgs.defines.c_str(),
            tuArgs.includePaths.empty() ? nullptr : tuArgs.includePaths.c_str(),
            tuArgs.preIncludes.empty() ? nullptr : tuArgs.preIncludes.c_str(),
            tuArgs.extraFlags.empty() ? nullptr : tuArgs.extraFlags.c_str());

        bool cdbChanged = false;
        std::wstring cdbDir = cfgMgr.EnsureCompileCommandsDir(
            tuArgs.prjPathW, tuArgs.filePathW, clangArgs, cdbChanged);

        bool justStarted = false;
        if (!client_.EnsureStarted(cdbDir, justStarted)) {
            return false;
        }
        if (cdbChanged && !justStarted) {
            client_.NotifyCompileCommandsChanged(cdbDir);
            outForceReopen = true;
        }
        return true;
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
        bool forceReopen = false;
        if (!PrepareSession(task.args, forceReopen)) {
            if (!task.isDirectPopup) NotifyCompletionDone(task.tu, true);
            return;
        }

        uint64_t seqBefore = client_.CurrentDiagSeq(task.uri);
        std::string rawBuf;
        bool wasAcp = false;
        int32_t docVer = 0;
        bool justOpened = SyncUnsavedFiles(task.unsaved, task.uri, task.args.filePathW,
                                           task.args.compilerFlags, forceReopen,
                                           rawBuf, wasAcp, docVer);
        if (justOpened) {
            PublishedDiagnostics warmup;
            client_.WaitForDiagnostics(task.uri, seqBefore, docVer, 2500, warmup);
        }

        uint32_t queryCol = ResolveCompletionQueryCol(
            rawBuf, task.line, task.column, task.caretLine, task.caretCol,
            task.actionKind, task.isDirectPopup, task.injectedPrefix, task.typedPrefix);
        LspPos pos = MapKeilPosToLsp(rawBuf, wasAcp, task.line, queryCol, client_.UsesUtf8Offsets());

        if (task.actionKind == 1 || task.actionKind == 2 || task.actionKind == 3) {
            JsonValue res;
            bool ok = client_.RequestCompletion(task.uri, pos.line, pos.character, task.triggerChar, 5000, res);

            const JsonValue* itemsArr = nullptr;
            auto sortedItems = ok ? BuildSortedCompletionItems(res, &itemsArr) : std::vector<std::string>{};

            auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(
                std::chrono::steady_clock::now() - t0).count();

            if (task.isDirectPopup) {
                std::vector<std::string> filtered;
                bool show = FilterDirectPopupItems(sortedItems, task.typedPrefix, filtered);
                LogMsg(2, "DirectRetrigger prefix='%s' (%s:%u:%u) -> %zu/%zu items in %lld ms",
                       task.typedPrefix.c_str(), WideToUtf8(task.args.filePathW).c_str(),
                       task.line, queryCol, filtered.size(), sortedItems.size(), static_cast<long long>(ms));
                if (show) {
                    EditorAssist::Instance().PostDirectPopup(
                        task.targetHwnd, task.expectedPos, task.typedPrefix.size(),
                        JoinCompletionItems(filtered, task.listSeparator));
                }
                return;
            }

            std::string joined = JoinCompletionItems(sortedItems, task.listSeparator);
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

            LogMsg(2, "Completion action=%d prefix='%s' inj=%d (%s:%u:%u q=%u:%u) -> %zu items in %lld ms",
                   task.actionKind, task.typedPrefix.c_str(), task.injectedPrefix ? 1 : 0,
                   WideToUtf8(task.args.filePathW).c_str(),
                   task.line, task.column, task.line, queryCol,
                   sortedItems.size(), static_cast<long long>(ms));

            NotifyCompletionDone(task.tu, false);
        } else if (task.actionKind == 4 || task.actionKind == 5 || task.actionKind == 10) {
            JsonValue res;
            bool ok = client_.RequestSignatureHelp(task.uri, pos.line, pos.character, task.triggerChar, 4000, res);

            std::string calltip;
            int32_t hlStart = -1;
            int32_t hlEnd = -1;
            if (ok) {
                ParseSignatureHelpResult(res, calltip, hlStart, hlEnd);
            }

            WaitForSingleObject(task.tu->data.hMutex, INFINITE);
            task.tu->data.calltipResult = std::move(calltip);
            task.tu->data.calltipHighlightStart = hlStart;
            task.tu->data.calltipHighlightEnd = hlEnd;
            task.tu->data.hasError = ok ? 0 : 1;
            ReleaseMutex(task.tu->data.hMutex);

            auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(
                std::chrono::steady_clock::now() - t0).count();
            LogMsg(2, "SignatureHelp action=%d (%s:%u:%u) -> len=%zu hl=[%d,%d] in %lld ms",
                   task.actionKind, WideToUtf8(task.args.filePathW).c_str(), task.line, task.column,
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
        if (cb) cb(0x4c, &tu->data);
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
            if (task) RunSyntaxTask(*task);
        }
    }

    void RunSyntaxTask(SyntaxTask& task) {
        auto t0 = std::chrono::steady_clock::now();
        bool forceReopen = false;
        if (!PrepareSession(task.args, forceReopen)) return;

        uint64_t seqBefore = client_.CurrentDiagSeq(task.uri);
        std::string rawBuf;
        bool wasAcp = false;
        int32_t docVer = 0;
        SyncUnsavedFiles(task.unsaved, task.uri, task.args.filePathW,
                         task.args.compilerFlags, forceReopen, rawBuf, wasAcp, docVer);

        PublishedDiagnostics pd;
        bool gotFresh = client_.WaitForDiagnostics(task.uri, seqBefore, docVer, 4000, pd);

        std::vector<DiagItem> diagList;
        if (gotFresh) {
            diagList = BuildKeilDiagnostics(pd, rawBuf, wasAcp, client_.UsesUtf8Offsets(), task.args.filePathW);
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

        auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(
            std::chrono::steady_clock::now() - t0).count();
        LogMsg(2, "CheckSyntax (%s) -> %zu diags in %lld ms",
               WideToUtf8(task.args.filePathW).c_str(), pd.items.size(), static_cast<long long>(ms));

        if (cb) cb(0x49, &task.tu->data);
    }

    std::shared_ptr<TUObject> FindTuForHwnd(HWND hwnd) {
        std::wstring title = sci::ReadWindowTitle(hwnd);
        std::wstring titleBase = title;
        size_t sl = titleBase.find_last_of(L"\\/");
        if (sl != std::wstring::npos) titleBase = titleBase.substr(sl + 1);
        if (!titleBase.empty()) {
            CharLowerBuffW(titleBase.data(), static_cast<DWORD>(titleBase.size()));
        }

        std::lock_guard<std::mutex> lk(tuMu_);
        auto pickByKey = [&](const std::wstring& k) -> std::shared_ptr<TUObject> {
            auto it1 = ccMap_.find(k);
            if (it1 != ccMap_.end() && it1->second->cachedArgs.valid) return it1->second;
            auto it2 = syntaxMap_.find(k);
            if (it2 != syntaxMap_.end() && it2->second->cachedArgs.valid) return it2->second;
            return nullptr;
        };

        auto hit = hwndToKey_.find(hwnd);
        if (hit != hwndToKey_.end()) {
            if (auto found = pickByKey(hit->second)) return found;
        }

        if (!titleBase.empty()) {
            auto matchMap = [&](const std::map<std::wstring, std::shared_ptr<TUObject>>& m) -> std::shared_ptr<TUObject> {
                for (const auto& [k, obj] : m) {
                    if (!obj->cachedArgs.valid) continue;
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
    std::mutex sessionMu_;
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
