#include "bridge_engine.h"

#include "completion_service.h"
#include "config.h"
#include "encoding.h"
#include "scintilla_bridge.h"
#include "syntax_service.h"

#include <chrono>
#include <cstring>

namespace fk {

namespace {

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

} // namespace

BridgeEngine& BridgeEngine::Instance() {
    static BridgeEngine inst;
    return inst;
}

void BridgeEngine::SetSelfModule(HMODULE selfModule) {
    selfModule_ = selfModule;
}

BridgeEngine::~BridgeEngine() {
    stopWorkers_.store(true);
    EditorAssist::Instance().DetachOnExit();
    client_.ForceTerminateOnExit();
    if (ccThread_.joinable()) ccThread_.detach();
    if (synThread_.joinable()) synThread_.detach();
}

bool BridgeEngine::Init(int mode, std::shared_ptr<IKeilAbiAdapter> adapter) {
    std::lock_guard<std::mutex> lk(stateMu_);
    if (mode == 2) {
        ShutdownLocked();
        return true;
    }

    if (adapter) {
        adapter_ = std::move(adapter);
    }

    if (!adapter_ || !adapter_->IsSupported()) {
        LogMsg(1, "BridgeEngine inactive: ABI profile '%s' is not supported for this host.",
               adapter_ ? adapter_->ProfileName() : "none");
        return false;
    }

    if (initialized_) return true;

    ConfigManager::Instance().Initialize(selfModule_);
    EditorAssist::Instance().SetDirectCompletionCallbacks(
        [this]() { return hasAnyTu_.load(); },
        [this](DirectCompletionRequest&& req) { ScheduleDirectScintillaCompletion(std::move(req)); });
    EditorAssist::Instance().InstallOnCurrentThread();

    stopWorkers_.store(false);
    ccThread_ = std::thread(&BridgeEngine::CompletionWorkerLoop, this);
    synThread_ = std::thread(&BridgeEngine::SyntaxWorkerLoop, this);
    initialized_ = true;
    LogMsg(1, "BridgeEngine started (mode=%d abi=%s)", mode, adapter_->ProfileName());
    return true;
}

bool BridgeEngine::IsFeatureAvailable(int featureId) const {
    if (featureId != 1) return false;
    std::lock_guard<std::mutex> lk(stateMu_);
    return adapter_ && adapter_->IsSupported();
}

std::shared_ptr<IKeilAbiAdapter> BridgeEngine::ActiveAdapter() const {
    std::lock_guard<std::mutex> lk(stateMu_);
    return adapter_;
}

void* BridgeEngine::CreateOrGetTU(int actionKind, const char* filePathAcp, const char* prjPathAcp) {
    if (!filePathAcp || !*filePathAcp) return nullptr;

    std::shared_ptr<IKeilAbiAdapter> adapter;
    {
        std::lock_guard<std::mutex> lk(stateMu_);
        adapter = adapter_;
        if (!adapter || !adapter->IsSupported()) return nullptr;
        if (!initialized_) {
            ConfigManager::Instance().Initialize(selfModule_);
            stopWorkers_.store(false);
            ccThread_ = std::thread(&BridgeEngine::CompletionWorkerLoop, this);
            synThread_ = std::thread(&BridgeEngine::SyntaxWorkerLoop, this);
            initialized_ = true;
        }
    }

    const bool isSyntax = (actionKind == 7 || actionKind == 8);
    std::wstring fileW = NormalizePathWide(AcpToWide(filePathAcp));
    std::wstring keyW = CanonicalKeyWide(fileW);

    std::shared_ptr<TuSession> tu;
    {
        std::lock_guard<std::mutex> lk(tuMu_);
        auto& mapRef = isSyntax ? syntaxMap_ : ccMap_;
        auto it = mapRef.find(keyW);
        if (it == mapRef.end()) {
            auto handle = adapter->CreateTuHandle();
            if (!handle) return nullptr;
            tu = std::make_shared<TuSession>();
            tu->handle = std::move(handle);
            tu->isSyntax = isSyntax;
            tu->canonKeyW = keyW;
            tu->uri = PathWideToFileUri(fileW);
            mapRef[keyW] = tu;
        } else {
            tu = it->second;
        }
        hasAnyTu_.store(true);
    }

    tu->handle->ResetForAction(actionKind, filePathAcp, prjPathAcp);
    return tu->handle->RawAbiPtr();
}

const char* BridgeEngine::ScheduleCodeCompletion(const char* filePathAcp, const void* rawUnsavedVec) {
    if (!filePathAcp || !*filePathAcp) return nullptr;

    auto adapter = ActiveAdapter();
    if (!adapter || !adapter->IsSupported()) return nullptr;

    std::wstring keyW = CanonicalKeyWide(AcpToWide(filePathAcp));
    std::shared_ptr<TuSession> tu;
    {
        std::lock_guard<std::mutex> lk(tuMu_);
        auto it = ccMap_.find(keyW);
        if (it == ccMap_.end()) return nullptr;
        tu = it->second;
    }

    TuCompletionSnapshot snap = tu->handle->SnapshotForCompletion();

    auto task = std::make_shared<CompletionTask>();
    task->tu = tu;
    task->doneFlag = std::make_shared<std::atomic<bool>>(false);
    task->args = std::move(snap.args);
    task->uri = PathWideToFileUri(task->args.filePathW);
    task->line = snap.line;
    task->column = snap.column;
    task->caretLine = snap.caretLine;
    task->caretCol = snap.caretCol;
    task->actionKind = snap.actionKind;
    task->triggerChar = snap.triggerChar;
    task->listSeparator = snap.listSeparator ? snap.listSeparator : ' ';
    task->currentWord = std::move(snap.currentWord);

    HWND focus = GetFocus();
    const bool focusIsSci = sci::IsScintillaHwnd(focus);
    task->targetHwnd = focusIsSci ? focus : nullptr;
    {
        std::lock_guard<std::mutex> lk(tuMu_);
        tu->cachedArgs = task->args;
        if (focusIsSci) hwndToKey_[focus] = keyW;
    }

    if (focusIsSci && (task->actionKind == 1 || task->actionKind == 2)) {
        task->typedPrefix = sci::ReadTypedIdentifierAtCaret(focus);
    }

    task->unsaved = adapter->UnpackUnsavedFiles(rawUnsavedVec);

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

void BridgeEngine::ScheduleCheckSyntax(const char* filePathAcp, const void* rawUnsavedVec) {
    if (!filePathAcp || !*filePathAcp) return;

    auto adapter = ActiveAdapter();
    if (!adapter || !adapter->IsSupported()) return;

    std::wstring keyW = CanonicalKeyWide(AcpToWide(filePathAcp));
    std::shared_ptr<TuSession> tu;
    {
        std::lock_guard<std::mutex> lk(tuMu_);
        auto it = syntaxMap_.find(keyW);
        if (it == syntaxMap_.end()) return;
        tu = it->second;
    }

    TuSyntaxSnapshot snap = tu->handle->SnapshotForSyntax();

    auto task = std::make_shared<SyntaxTask>();
    task->tu = tu;
    task->args = std::move(snap.args);
    task->uri = PathWideToFileUri(task->args.filePathW);
    task->needReparse = snap.needReparse;

    {
        std::lock_guard<std::mutex> lk(tuMu_);
        tu->cachedArgs = task->args;
    }

    task->unsaved = adapter->UnpackUnsavedFiles(rawUnsavedVec);

    {
        std::lock_guard<std::mutex> lk(synQueueMu_);
        pendingSynTasks_[keyW] = task;
    }
    synQueueCv_.notify_one();
}

void BridgeEngine::RemoveFile(const char* filePathAcp) {
    if (!filePathAcp || !*filePathAcp) return;
    std::wstring fileW = NormalizePathWide(AcpToWide(filePathAcp));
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

void BridgeEngine::RegisterProject(const char* prjPathAcp, const void* rawFileListVec) {
    if (!prjPathAcp || !*prjPathAcp) return;
    auto adapter = ActiveAdapter();
    if (!adapter || !adapter->IsSupported()) return;

    std::wstring prjW = NormalizePathWide(AcpToWide(prjPathAcp));
    std::vector<std::wstring> filesW = adapter->UnpackProjectFileList(rawFileListVec);
    ConfigManager::Instance().RegisterProjectFiles(prjW, filesW);
}

void BridgeEngine::NotifyStatus(void* rawStatusCb, const char* text) {
    auto adapter = ActiveAdapter();
    if (adapter) {
        adapter->NotifyStatusCallback(rawStatusCb, text);
    }
}

void BridgeEngine::ScheduleDirectScintillaCompletion(DirectCompletionRequest&& req) {
    std::shared_ptr<TuSession> tu = FindTuForHwnd(req.hwnd);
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

    UnsavedFileCopy copy;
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

void BridgeEngine::ShutdownLocked() {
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
    LogMsg(1, "BridgeEngine shut down cleanly.");
}

bool BridgeEngine::PrepareSession(const TuArgs& tuArgs, bool& outForceReopen) {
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

bool BridgeEngine::SyncUnsavedFiles(const std::vector<UnsavedFileCopy>& unsaved,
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

void BridgeEngine::CompletionWorkerLoop() {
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

void BridgeEngine::RunCompletionTask(CompletionTask& task) {
    auto t0 = std::chrono::steady_clock::now();
    bool forceReopen = false;
    if (!PrepareSession(task.args, forceReopen)) {
        if (!task.isDirectPopup) task.tu->handle->NotifyCompletionDone(true);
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
        auto callableSymbols = ok ? ExtractCallableCompletionSymbols(res) : std::unordered_set<std::string>{};

        auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(
            std::chrono::steady_clock::now() - t0).count();

        if (task.isDirectPopup) {
            std::vector<std::string> filtered;
            bool show = FilterDirectPopupItems(sortedItems, task.typedPrefix, filtered);
            LogMsg(2, "DirectRetrigger prefix='%s' (%s:%u:%u) -> %zu/%zu items in %lld ms",
                   task.typedPrefix.c_str(), WideToUtf8(task.args.filePathW).c_str(),
                   task.line, queryCol, filtered.size(), sortedItems.size(), static_cast<long long>(ms));
            if (show) {
                EditorAssist::Instance().UpdateCallableCompletions(task.targetHwnd, std::move(callableSymbols));
                EditorAssist::Instance().PostDirectPopup(
                    task.targetHwnd, task.expectedPos, task.typedPrefix.size(),
                    JoinCompletionItems(filtered, task.listSeparator));
            }
            return;
        }

        if (ok) {
            EditorAssist::Instance().UpdateCallableCompletions(task.targetHwnd, std::move(callableSymbols));
        }

        CompletionOutcome outcome;
        outcome.ok = ok;
        outcome.completionList = JoinCompletionItems(sortedItems, task.listSeparator);
        if (task.triggerChar == 0x05 && itemsArr) {
            if (DetectPointerArrowFixit(*itemsArr)) {
                outcome.updateTriggerChar = true;
                outcome.newTriggerChar = '>';
            } else if (!sortedItems.empty()) {
                outcome.updateTriggerChar = true;
                outcome.newTriggerChar = '.';
            }
        }

        LogMsg(2, "Completion action=%d prefix='%s' inj=%d (%s:%u:%u q=%u:%u) -> %zu items in %lld ms",
               task.actionKind, task.typedPrefix.c_str(), task.injectedPrefix ? 1 : 0,
               WideToUtf8(task.args.filePathW).c_str(),
               task.line, task.column, task.line, queryCol,
               sortedItems.size(), static_cast<long long>(ms));

        task.tu->handle->PublishCompletion(outcome);
    } else if (task.actionKind == 4 || task.actionKind == 5 || task.actionKind == 10) {
        JsonValue res;
        bool ok = client_.RequestSignatureHelp(task.uri, pos.line, pos.character, task.triggerChar, 4000, res);

        SignatureOutcome outcome;
        outcome.ok = ok;
        if (ok) {
            ParseSignatureHelpResult(res, outcome.calltip, outcome.highlightStart, outcome.highlightEnd);
        }

        auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(
            std::chrono::steady_clock::now() - t0).count();
        LogMsg(2, "SignatureHelp action=%d (%s:%u:%u) -> len=%zu hl=[%d,%d] in %lld ms",
               task.actionKind, WideToUtf8(task.args.filePathW).c_str(), task.line, task.column,
               outcome.calltip.size(), outcome.highlightStart, outcome.highlightEnd, static_cast<long long>(ms));

        task.tu->handle->PublishSignatureHelp(outcome);
    } else {
        task.tu->handle->NotifyCompletionDone(false);
    }
}

void BridgeEngine::SyntaxWorkerLoop() {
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

void BridgeEngine::RunSyntaxTask(SyntaxTask& task) {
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

    SyntaxOutcome outcome;
    outcome.ok = true;
    if (gotFresh) {
        outcome.diagnostics = BuildKeilDiagnostics(
            pd, rawBuf, wasAcp, client_.UsesUtf8Offsets(), task.args.filePathW);
    }

    auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(
        std::chrono::steady_clock::now() - t0).count();
    LogMsg(2, "CheckSyntax (%s) -> %zu diags in %lld ms",
           WideToUtf8(task.args.filePathW).c_str(), pd.items.size(), static_cast<long long>(ms));

    task.tu->handle->PublishDiagnostics(outcome);
}

std::shared_ptr<BridgeEngine::TuSession> BridgeEngine::FindTuForHwnd(HWND hwnd) {
    std::wstring title = sci::ReadWindowTitle(hwnd);
    std::wstring titleBase = title;
    size_t sl = titleBase.find_last_of(L"\\/");
    if (sl != std::wstring::npos) titleBase = titleBase.substr(sl + 1);
    if (!titleBase.empty()) {
        CharLowerBuffW(titleBase.data(), static_cast<DWORD>(titleBase.size()));
    }

    std::lock_guard<std::mutex> lk(tuMu_);
    auto pickByKey = [&](const std::wstring& k) -> std::shared_ptr<TuSession> {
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
        auto matchMap = [&](const std::map<std::wstring, std::shared_ptr<TuSession>>& m) -> std::shared_ptr<TuSession> {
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

} // namespace fk
