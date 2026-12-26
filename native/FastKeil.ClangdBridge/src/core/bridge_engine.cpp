#include "bridge_engine.h"

#include "completion_service.h"
#include "config.h"
#include "encoding.h"
#include "scintilla_bridge.h"
#include "syntax_service.h"

#include <algorithm>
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
    if (worker_.joinable()) worker_.detach();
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
    client_.SetDiagnosticsCallback([this](const PublishedDiagnostics&) {
        {
            std::lock_guard lk(queueMu_);
            diagnosticsReady_ = true;
        }
        queueCv_.notify_one();
    });
    worker_ = std::thread(&BridgeEngine::WorkerLoop, this);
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
        if (!initialized_) return nullptr;
    }

    const bool isSyntax = (actionKind == 7 || actionKind == 8);
    std::wstring fileW = NormalizePathWide(AcpToWide(filePathAcp));
    std::wstring keyW = CanonicalKeyWide(fileW);
    const auto projectKey = prjPathAcp ? CanonicalKeyWide(AcpToWide(prjPathAcp)) : L"";

    std::shared_ptr<TuSession> tu, previous;
    {
        std::lock_guard<std::mutex> lk(tuMu_);
        auto& mapRef = isSyntax ? syntaxMap_ : ccMap_;
        auto it = mapRef.find(keyW);
        if (it == mapRef.end() || it->second->projectKey != projectKey) {
            if (it != mapRef.end()) previous = it->second;
            auto handle = adapter->CreateTuHandle();
            if (!handle) return nullptr;
            tu = std::make_shared<TuSession>();
            tu->handle = std::move(handle);
            tu->projectKey = projectKey;
            tu->uri = PathWideToFileUri(fileW);
            mapRef[keyW] = tu;
        } else {
            tu = it->second;
        }
        hasAnyTu_.store(true);
    }

    if (previous) {
        std::lock_guard lock(previous->gate);
        previous->retired = true;
        previous->completion.request_stop();
        previous->syntax.request_stop();
    }
    std::lock_guard lock(tu->gate);
    if (tu->retired) return nullptr;
    (isSyntax ? tu->syntax : tu->completion).request_stop();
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

    TuCompletionSnapshot snap;
    std::stop_token cancel;
    {
        std::lock_guard lock(tu->gate);
        if (tu->retired) return nullptr;
        tu->completion.request_stop();
        tu->completion = std::stop_source{};
        cancel = tu->completion.get_token();
        snap = tu->handle->SnapshotForCompletion();
    }

    auto task = std::make_shared<CompletionTask>();
    task->tu = tu;
    task->cancel = cancel;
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
    bool focusIsSci = sci::IsScintillaHwnd(focus);
    if (focusIsSci) {
        const auto title = sci::ReadWindowTitle(focus);
        focusIsSci = !sci::ResolveEditorKey(title, keyW, {keyW}).empty();
    }
    task->targetHwnd = focusIsSci ? focus : nullptr;
    task->document = focusIsSci ? sci::GetDocumentPointer(focus) : 0;
    {
        std::lock_guard<std::mutex> lk(tuMu_);
        if (task->cancel.stop_requested()) return nullptr;
        tu->cachedArgs = task->args;
        if (focusIsSci) hwndToKey_[focus] = {keyW, task->document};
    }

    if (focusIsSci && (task->actionKind == 1 || task->actionKind == 2)) {
        task->typedPrefix = sci::ReadTypedIdentifierAtCaret(focus);
    }
    // Query Scintilla styles on the UI thread only. Member/signature requests never need snippets.
    if (task->actionKind >= 1 && task->actionKind <= 3 &&
        std::string_view(".>:\x05").find(task->triggerChar) == std::string_view::npos) {
        const auto pos = focusIsSci ? sci::GetCurrentPos(focus) : 0;
        task->allowSnippets = !focusIsSci || (pos > 0 && sci::IsCppEditor(focus) &&
            !sci::IsReadOnly(focus) && !sci::HasSelection(focus) &&
            !sci::IsForbiddenCppStyle(sci::GetStyleAt(focus, pos - 1)));
    }

    task->unsaved = adapter->UnpackUnsavedFiles(rawUnsavedVec);

    // UV4 may omit the current edit or truncate the buffer at a member operator.
    // Use one live snapshot for both the query position and the text sent to clangd.
    auto target = std::find_if(task->unsaved.begin(), task->unsaved.end(), [&](const auto& u) {
        return _stricmp(u.uri.c_str(), task->uri.c_str()) == 0;
    });
    const bool padded = target != task->unsaved.end() && target->padTrailing;
    if (focusIsSci && (padded || !task->typedPrefix.empty())) {
        const auto pos = sci::GetCurrentPos(focus);
        const auto line = sci::GetLineFromPos(focus, pos);
        const auto start = sci::GetPosFromLine(focus, line);
        std::string fullDoc;
        if (start >= 0 && pos >= start && static_cast<uint32_t>(line + 1) == task->line &&
            sci::ReadDocument(focus, fullDoc) && static_cast<size_t>(pos) <= fullDoc.size()) {
            if (target == task->unsaved.end()) {
                task->unsaved.emplace_back();
                target = std::prev(task->unsaved.end());
                target->pathW = task->args.filePathW;
                target->uri = task->uri;
            }
            target->rawBytes = std::move(fullDoc);
            target->padTrailing = false;
            task->column = static_cast<uint32_t>(pos - start + 1);
            task->columnAtCaret = true;
        }
    }
    if (padded && target->padTrailing && !task->typedPrefix.empty()) {
        if (target->rawBytes.ends_with("  ")) target->rawBytes.resize(target->rawBytes.size() - 2);
        target->rawBytes.append(task->typedPrefix);
        task->injectedPrefix = true;
    }

    QueueCompletion(task);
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

    auto task = std::make_shared<SyntaxTask>();
    TuSyntaxSnapshot snap;
    {
        std::lock_guard lock(tu->gate);
        if (tu->retired) return;
        tu->syntax.request_stop();
        tu->syntax = std::stop_source{};
        task->cancel = tu->syntax.get_token();
        snap = tu->handle->SnapshotForSyntax();
    }
    task->tu = tu;
    task->args = std::move(snap.args);
    task->uri = PathWideToFileUri(task->args.filePathW);
    task->needReparse = snap.needReparse;

    {
        std::lock_guard<std::mutex> lk(tuMu_);
        tu->cachedArgs = task->args;
    }

    task->unsaved = adapter->UnpackUnsavedFiles(rawUnsavedVec);

    Enqueue([this, task] { RunSyntaxTask(task); }, task->cancel);
}

void BridgeEngine::RemoveFile(const char* filePathAcp) {
    if (filePathAcp && *filePathAcp) Retire(CanonicalKeyWide(AcpToWide(filePathAcp)), false);
}

void BridgeEngine::CloseProject(const char* prjPathAcp) {
    if (prjPathAcp && *prjPathAcp) Retire(CanonicalKeyWide(AcpToWide(prjPathAcp)), true);
}

void BridgeEngine::Retire(const std::wstring& key, bool byProject) {
    std::vector<std::shared_ptr<TuSession>> retired;
    {
        std::lock_guard lk(tuMu_);
        for (auto* sessions : {&ccMap_, &syntaxMap_}) {
            std::erase_if(*sessions, [&](const auto& entry) {
                if ((byProject ? entry.second->projectKey : entry.first) != key) return false;
                retired.push_back(entry.second);
                return true;
            });
        }
        std::erase_if(hwndToKey_, [&](const auto& entry) {
            return !ccMap_.contains(entry.second.key) && !syntaxMap_.contains(entry.second.key);
        });
        hasAnyTu_.store(!ccMap_.empty() || !syntaxMap_.empty());
    }
    for (auto& tu : retired) {
        std::lock_guard lock(tu->gate);
        tu->retired = true;
        tu->completion.request_stop();
        tu->syntax.request_stop();
    }
    Enqueue([this, key, byProject] {
        if (byProject) {
            ConfigManager::Instance().CloseProject(key);
            if (activeProject_ == key) {
                client_.Shutdown();
                activeProject_.clear();
                awaiting_.clear();
            }
        } else {
            const auto uri = PathWideToFileUri(key);
            client_.CloseDocument(uri);
            awaiting_.erase(NormalizeUriKey(uri));
        }
    });
}

void BridgeEngine::RegisterProject(const char* prjPathAcp, const void* rawFileListVec) {
    if (!prjPathAcp || !*prjPathAcp) return;
    auto adapter = ActiveAdapter();
    if (!adapter || !adapter->IsSupported()) return;

    std::wstring prjW = NormalizePathWide(AcpToWide(prjPathAcp));
    std::vector<std::wstring> filesW = adapter->UnpackProjectFileList(rawFileListVec);
    Enqueue([prjW, files = std::move(filesW)] {
        ConfigManager::Instance().RegisterProjectFiles(prjW, files);
    });
}

void BridgeEngine::NotifyStatus(void* rawStatusCb, const char* text) {
    auto adapter = ActiveAdapter();
    if (adapter) {
        adapter->NotifyStatusCallback(rawStatusCb, text);
    }
}

void BridgeEngine::ScheduleDirectScintillaCompletion(DirectCompletionRequest&& req) {
    std::shared_ptr<TuSession> tu = FindTuForHwnd(req.hwnd, req.document);
    if (!tu) return;

    auto task = std::make_shared<CompletionTask>();
    task->tu = tu;
    {
        std::lock_guard lock(tu->gate);
        if (tu->retired) return;
        tu->completion.request_stop();
        tu->completion = std::stop_source{};
        task->cancel = tu->completion.get_token();
    }
    task->isDirectPopup = true;
    task->allowSnippets = true; // OnRetriggerTimer already checked the editor and lexer style.
    task->columnAtCaret = true;
    task->targetHwnd = req.hwnd;
    task->expectedPos = req.caretPos;
    task->document = req.document;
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

    QueueCompletion(task);
}

void BridgeEngine::Enqueue(std::function<void()> run, std::stop_token cancel) {
    {
        std::lock_guard lk(queueMu_);
        if (stopWorkers_ || cancel.stop_requested()) return;
        std::erase_if(queue_, [](const Work& work) { return work.cancel.stop_requested(); });
        queue_.push_back({std::move(run), cancel});
    }
    queueCv_.notify_one();
}

void BridgeEngine::QueueCompletion(const std::shared_ptr<CompletionTask>& task) {
    Enqueue([this, task] { RunCompletionTask(*task); }, task->cancel);
}

void BridgeEngine::ShutdownLocked() {
    if (!initialized_) return;
    std::vector<std::shared_ptr<TuSession>> sessions;
    {
        std::lock_guard lk(queueMu_);
        stopWorkers_.store(true);
        queue_.clear();
    }
    queueCv_.notify_all();
    {
        std::lock_guard lk(tuMu_);
        for (auto* map : {&ccMap_, &syntaxMap_})
            for (auto& entry : *map) sessions.push_back(entry.second);
    }
    for (auto& tu : sessions) {
        std::lock_guard lock(tu->gate);
        tu->retired = true;
        tu->completion.request_stop();
        tu->syntax.request_stop();
    }
    if (worker_.joinable()) worker_.join();
    EditorAssist::Instance().Uninstall();
    client_.Shutdown();
    awaiting_.clear();
    activeProject_.clear();
    ConfigManager::Instance().ClearProjects();
    {
        std::lock_guard<std::mutex> lk(tuMu_);
        ccMap_.clear();
        syntaxMap_.clear();
        hwndToKey_.clear();
        hasAnyTu_.store(false);
    }
    adapter_.reset();
    initialized_ = false;
    LogMsg(1, "BridgeEngine shut down cleanly.");
}

bool BridgeEngine::PrepareSession(const TuArgs& tuArgs, bool& outForceReopen) {
    outForceReopen = false;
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
    activeProject_ = CanonicalKeyWide(tuArgs.prjPathW);
    if (justStarted) awaiting_.clear();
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

void BridgeEngine::WorkerLoop() {
    while (!stopWorkers_) {
        Work work;
        {
            std::unique_lock lk(queueMu_);
            auto ready = [&] { return stopWorkers_ || diagnosticsReady_ || !queue_.empty(); };
            if (awaiting_.empty()) {
                queueCv_.wait(lk, ready);
            } else {
                auto deadline = std::chrono::steady_clock::time_point::max();
                for (const auto& entry : awaiting_)
                    deadline = std::min(deadline, entry.second->deadline);
                queueCv_.wait_until(lk, deadline, ready);
            }
            if (stopWorkers_) break;
            diagnosticsReady_ = false;
            if (!queue_.empty()) {
                work = std::move(queue_.front());
                queue_.pop_front();
            }
        }
        if (work.run && !work.cancel.stop_requested()) work.run();
        DeliverDiagnostics();
    }
}

void BridgeEngine::RunCompletionTask(CompletionTask& task) {
    auto t0 = std::chrono::steady_clock::now();
    bool forceReopen = false;
    if (!PrepareSession(task.args, forceReopen)) {
        std::lock_guard lock(task.tu->gate);
        if (!task.isDirectPopup && !task.cancel.stop_requested()) task.tu->handle->NotifyCompletionDone(true);
        return;
    }

    if (task.cancel.stop_requested()) return;
    uint64_t seqBefore = client_.CurrentDiagSeq(task.uri);
    std::string rawBuf;
    bool wasAcp = false;
    int32_t docVer = 0;
    bool justOpened = SyncUnsavedFiles(task.unsaved, task.uri, task.args.filePathW,
                                       task.args.compilerFlags, forceReopen,
                                       rawBuf, wasAcp, docVer);
    if (justOpened) {
        PublishedDiagnostics warmup;
        client_.WaitForDiagnostics(task.uri, seqBefore, docVer, 2500, warmup, task.cancel);
    }

    if (task.cancel.stop_requested()) return;
    uint32_t queryCol = ResolveCompletionQueryCol(
        rawBuf, task.line, task.column, task.caretLine, task.caretCol,
        task.actionKind, task.columnAtCaret, task.injectedPrefix, task.typedPrefix);
    LspPos pos = MapKeilPosToLsp(rawBuf, wasAcp, task.line, queryCol, client_.UsesUtf8Offsets());

    if (task.actionKind == 1 || task.actionKind == 2 || task.actionKind == 3) {
        JsonValue res;
        bool ok = client_.RequestCompletion(task.uri, pos.line, pos.character, task.triggerChar, 5000, res, task.cancel);
        if (task.cancel.stop_requested() || stopWorkers_) return;

        const JsonValue* itemsArr = nullptr;
        std::unordered_set<std::string> snippets;
        if (task.allowSnippets && task.line && queryCol) {
            snippets = EditorAssist::Instance().SnippetCandidates(ExtractLine(rawBuf, task.line - 1), queryCol - 1);
        }
        const bool exactSnippet = snippets.contains(task.typedPrefix);
        auto sortedItems = BuildSortedCompletionItems(res, &itemsArr, std::move(snippets));
        auto callableSymbols = ok ? ExtractCallableCompletionSymbols(res) : std::unordered_set<std::string>{};

        auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(
            std::chrono::steady_clock::now() - t0).count();

        std::lock_guard lock(task.tu->gate);
        if (task.cancel.stop_requested() || stopWorkers_) return;
        if (task.isDirectPopup) {
            std::vector<std::string> filtered;
            bool show = FilterDirectPopupItems(sortedItems, task.typedPrefix, filtered, exactSnippet);
            LogMsg(2, "DirectRetrigger prefix='%s' (%s:%u:%u) -> %zu/%zu items in %lld ms",
                   task.typedPrefix.c_str(), WideToUtf8(task.args.filePathW).c_str(),
                   task.line, queryCol, filtered.size(), sortedItems.size(), static_cast<long long>(ms));
            if (show) {
                EditorAssist::Instance().UpdateCallableCompletions(task.targetHwnd, std::move(callableSymbols), task.cancel);
                EditorAssist::Instance().PostDirectPopup(
                    task.targetHwnd, task.document, task.expectedPos, task.typedPrefix,
                    JoinCompletionItems(filtered, task.listSeparator), task.cancel);
            }
            return;
        }

        if (ok) {
            EditorAssist::Instance().UpdateCallableCompletions(task.targetHwnd, std::move(callableSymbols), task.cancel);
        }

        CompletionOutcome outcome;
        outcome.ok = ok || !sortedItems.empty();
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
        bool ok = client_.RequestSignatureHelp(task.uri, pos.line, pos.character, task.triggerChar, 4000, res, task.cancel);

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

        std::lock_guard lock(task.tu->gate);
        if (!task.cancel.stop_requested() && !stopWorkers_) task.tu->handle->PublishSignatureHelp(outcome);
    } else {
        std::lock_guard lock(task.tu->gate);
        if (!task.cancel.stop_requested() && !stopWorkers_) task.tu->handle->NotifyCompletionDone(false);
    }
}

void BridgeEngine::RunSyntaxTask(const std::shared_ptr<SyntaxTask>& task) {
    bool forceReopen = false;
    if (!PrepareSession(task->args, forceReopen)) {
        std::lock_guard lock(task->tu->gate);
        if (!task->cancel.stop_requested()) task->tu->handle->PublishDiagnostics({});
        return;
    }
    if (task->cancel.stop_requested()) return;
    SyncUnsavedFiles(task->unsaved, task->uri, task->args.filePathW, task->args.compilerFlags,
                     forceReopen || task->needReparse, task->raw, task->wasAcp, task->version);
    task->unsaved.clear();
    task->deadline = std::chrono::steady_clock::now() + std::chrono::seconds(4);
    awaiting_[NormalizeUriKey(task->uri)] = task;
}

void BridgeEngine::DeliverDiagnostics() {
    for (auto it = awaiting_.begin(); it != awaiting_.end();) {
        auto task = it->second;
        if (task->cancel.stop_requested()) {
            it = awaiting_.erase(it);
            continue;
        }
        PublishedDiagnostics pd;
        const bool available = client_.GetLatestDiagnostics(task->uri, pd);
        if (!available && std::chrono::steady_clock::now() < task->deadline) {
            ++it;
            continue;
        }
        it = awaiting_.erase(it);
        // Never map a newer buffer's coordinates onto the old snapshot.
        if (available && pd.version != task->version) continue;
        SyntaxOutcome outcome;
        outcome.ok = available;
        if (available) {
            outcome.diagnostics = BuildKeilDiagnostics(pd, task->raw, task->wasAcp,
                                                       client_.UsesUtf8Offsets(), task->args.filePathW);
        }
        std::lock_guard lock(task->tu->gate);
        if (!task->cancel.stop_requested() && !stopWorkers_) task->tu->handle->PublishDiagnostics(outcome);
    }
}

std::shared_ptr<BridgeEngine::TuSession> BridgeEngine::FindTuForHwnd(HWND hwnd, LRESULT document) {
    std::wstring title = sci::ReadWindowTitle(hwnd);
    std::lock_guard lk(tuMu_);
    std::vector<std::wstring> keys;
    for (auto* map : {&ccMap_, &syntaxMap_})
        for (const auto& [key, tu] : *map)
            if (tu->cachedArgs.valid) keys.push_back(key);

    auto binding = hwndToKey_.find(hwnd);
    const bool bound = binding != hwndToKey_.end() && binding->second.document == document;
    auto key = sci::ResolveEditorKey(title, bound ? binding->second.key : L"", keys);
    if (key.empty()) return nullptr;
    for (auto* map : {&ccMap_, &syntaxMap_}) {
        auto it = map->find(key);
        if (it != map->end() && it->second->cachedArgs.valid) return it->second;
    }
    return nullptr;
}

} // namespace fk
