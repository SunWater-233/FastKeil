#pragma once

#include "clangd_client.h"
#include "editor_assist.h"
#include "internal_types.h"
#include "ui_dispatcher.h"

#include <windows.h>
#include <atomic>
#include <condition_variable>
#include <chrono>
#include <deque>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

namespace fk {

// Keil-version-agnostic orchestration engine managing clangd sessions,
// background completion/syntax workers, and direct Scintilla editor assist.
class BridgeEngine {
public:
    static BridgeEngine& Instance();

    void SetSelfModule(HMODULE selfModule);

    // Initialize or shut down (mode == 2) using the resolved Keil ABI adapter.
    // Returns true if the engine is active and supported for the current host.
    bool Init(int mode, std::shared_ptr<IKeilAbiAdapter> adapter);

    bool IsFeatureAvailable(int featureId) const;
    std::shared_ptr<IKeilAbiAdapter> ActiveAdapter() const;

    void* CreateOrGetTU(int actionKind, const char* filePathAcp, const char* prjPathAcp);
    const char* ScheduleCodeCompletion(const char* filePathAcp, const void* rawUnsavedVec);
    void ScheduleCheckSyntax(const char* filePathAcp, const void* rawUnsavedVec);
    void RemoveFile(const char* filePathAcp);
    void CloseProject(const char* prjPathAcp);
    void RegisterProject(const char* prjPathAcp, const void* rawFileListVec);
    void NotifyStatus(void* rawStatusCb, const char* text);

private:
    struct TuSession {
        std::shared_ptr<IKeilTuHandle> handle;
        std::string uri;
        std::wstring projectKey;
        // Serialize ABI snapshots, resets and commits. Never held across a host call.
        std::mutex gate;
        std::atomic<bool> retired{false};
        bool notifying = false;
        std::stop_source completion;
        std::stop_source syntax;
        TuArgs cachedArgs;
    };

    struct Request {
        std::shared_ptr<TuSession> tu;
        std::stop_token cancel;
        uint64_t id = 0;
        int32_t actionKind = 0;
    };

    struct CompletionTask : Request {
        TuArgs args;
        std::string uri;
        uint32_t line = 0;
        uint32_t column = 0;
        uint32_t caretLine = 0;
        uint32_t caretCol = 0;
        char triggerChar = 0;
        char listSeparator = ' ';
        std::string currentWord;
        std::string typedPrefix;
        bool injectedPrefix = false;
        bool columnAtCaret = false;
        bool isDirectPopup = false;
        bool allowSnippets = false;
        HWND targetHwnd = nullptr;
        LRESULT expectedPos = 0;
        LRESULT document = 0;
        std::vector<UnsavedFileCopy> unsaved;
    };

    struct SyntaxTask : Request {
        TuArgs args;
        std::string uri;
        bool needReparse = false;
        int32_t version = 0;
        bool wasAcp = false;
        std::string raw;
        std::chrono::steady_clock::time_point deadline;
        std::vector<UnsavedFileCopy> unsaved;
    };

    BridgeEngine() = default;
    ~BridgeEngine();

    BridgeEngine(const BridgeEngine&) = delete;
    BridgeEngine& operator=(const BridgeEngine&) = delete;

    void Shutdown();
    void CancelSession(TuSession& tu);
    void PostResult(Request request, std::function<HostNotification(IKeilTuHandle&)> commit);
    bool PrepareSession(const TuArgs& tuArgs, bool& outForceReopen);
    bool SyncUnsavedFiles(const std::vector<UnsavedFileCopy>& unsaved,
                          const std::string& targetUri,
                          const std::wstring& targetPathW,
                          uint32_t compilerFlags,
                          bool forceReopenTarget,
                          std::string& outTargetRaw,
                          bool& outTargetWasAcp,
                          int32_t& outTargetVersion);

    void Enqueue(std::function<void()> run, std::stop_token cancel = {});
    void WorkerLoop();
    void Retire(const std::wstring& key, bool byProject);
    void DeliverDiagnostics();
    void QueueCompletion(const std::shared_ptr<CompletionTask>& task);
    void RunCompletionTask(CompletionTask& task);
    void RunSyntaxTask(const std::shared_ptr<SyntaxTask>& task);
    void ScheduleDirectScintillaCompletion(DirectCompletionRequest&& req);
    std::shared_ptr<TuSession> FindTuForHwnd(HWND hwnd, LRESULT document);

    HMODULE selfModule_ = nullptr;

    mutable std::mutex stateMu_;
    bool initialized_ = false;
    bool stopping_ = false;
    UiDispatcher results_;
    std::atomic<uint64_t> nextRequest_{1};
    std::shared_ptr<IKeilAbiAdapter> adapter_;
    std::atomic<bool> stopWorkers_{ true };
    std::atomic<bool> hasAnyTu_{ false };

    ClangdClient client_;

    std::mutex tuMu_;
    std::map<std::wstring, std::shared_ptr<TuSession>> ccMap_;
    std::map<std::wstring, std::shared_ptr<TuSession>> syntaxMap_;
    struct EditorBinding {
        std::wstring key;
        LRESULT document;
    };
    std::map<HWND, EditorBinding> hwndToKey_;

    // All session changes, document syncs and queries run in FIFO order. Syntax
    // waits are asynchronous, so a slow parse cannot hold up the next keystroke.
    struct Work {
        std::function<void()> run;
        std::stop_token cancel;
    };
    std::mutex queueMu_;
    std::condition_variable queueCv_;
    std::deque<Work> queue_;
    bool diagnosticsReady_ = false;
    std::thread worker_;
    std::wstring activeProject_;
    std::map<std::string, std::shared_ptr<SyntaxTask>> awaiting_;
};

} // namespace fk
