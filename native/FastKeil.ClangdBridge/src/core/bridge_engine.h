#pragma once

#include "clangd_client.h"
#include "editor_assist.h"
#include "internal_types.h"

#include <windows.h>
#include <atomic>
#include <condition_variable>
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
    void RegisterProject(const char* prjPathAcp, const void* rawFileListVec);
    void NotifyStatus(void* rawStatusCb, const char* text);

private:
    struct TuSession {
        std::shared_ptr<IKeilTuHandle> handle;
        std::wstring canonKeyW;
        std::string uri;
        bool isSyntax = false;
        TuArgs cachedArgs;
    };

    struct CompletionTask {
        std::shared_ptr<TuSession> tu;
        TuArgs args;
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
        std::vector<UnsavedFileCopy> unsaved;
        std::shared_ptr<std::atomic<bool>> doneFlag;
    };

    struct SyntaxTask {
        std::shared_ptr<TuSession> tu;
        TuArgs args;
        std::string uri;
        bool needReparse = false;
        std::vector<UnsavedFileCopy> unsaved;
    };

    BridgeEngine() = default;
    ~BridgeEngine();

    BridgeEngine(const BridgeEngine&) = delete;
    BridgeEngine& operator=(const BridgeEngine&) = delete;

    void ShutdownLocked();
    bool PrepareSession(const TuArgs& tuArgs, bool& outForceReopen);
    bool SyncUnsavedFiles(const std::vector<UnsavedFileCopy>& unsaved,
                          const std::string& targetUri,
                          const std::wstring& targetPathW,
                          uint32_t compilerFlags,
                          bool forceReopenTarget,
                          std::string& outTargetRaw,
                          bool& outTargetWasAcp,
                          int32_t& outTargetVersion);

    void CompletionWorkerLoop();
    void RunCompletionTask(CompletionTask& task);
    void SyntaxWorkerLoop();
    void RunSyntaxTask(SyntaxTask& task);
    void ScheduleDirectScintillaCompletion(DirectCompletionRequest&& req);
    std::shared_ptr<TuSession> FindTuForHwnd(HWND hwnd);

    HMODULE selfModule_ = nullptr;

    mutable std::mutex stateMu_;
    std::mutex sessionMu_;
    bool initialized_ = false;
    std::shared_ptr<IKeilAbiAdapter> adapter_;
    std::atomic<bool> stopWorkers_{ false };
    std::atomic<bool> hasAnyTu_{ false };

    ClangdClient client_;

    std::mutex tuMu_;
    std::map<std::wstring, std::shared_ptr<TuSession>> ccMap_;
    std::map<std::wstring, std::shared_ptr<TuSession>> syntaxMap_;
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

} // namespace fk
