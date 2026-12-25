#pragma once

#include "mini_json.h"

#include <windows.h>
#include <atomic>
#include <condition_variable>
#include <cstdint>
#include <functional>
#include <map>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

namespace fk {

struct LspDiag {
    int32_t  severity = 1; // LSP: 1=Error, 2=Warning, 3=Info, 4=Hint
    uint32_t startLine0 = 0;
    uint32_t startChar0 = 0;
    uint32_t endLine0 = 0;
    uint32_t endChar0 = 0;
    std::string message;
    std::string code;
};

struct PublishedDiagnostics {
    uint64_t seq = 0;
    int32_t version = -1;
    std::string uri;
    std::vector<LspDiag> items;
};

class ClangdClient {
public:
    using DiagCallback = std::function<void(const PublishedDiagnostics&)>;

    ClangdClient() = default;
    ~ClangdClient();

    ClangdClient(const ClangdClient&) = delete;
    ClangdClient& operator=(const ClangdClient&) = delete;

    void SetDiagnosticsCallback(DiagCallback cb);

    // Ensure clangd process is running and initialized for compileCommandsDirW.
    // Sets outJustStarted = true if a brand-new clangd process was launched.
    bool EnsureStarted(const std::wstring& compileCommandsDirW, bool& outJustStarted);
    void Shutdown();
    void ForceTerminateOnExit();

    // Reload compile_commands.json in clangd without restarting the process
    void NotifyCompileCommandsChanged(const std::wstring& compileCommandsDirW);

    // Sync document contents (returns true if didOpen or didChange was sent;
    // outJustOpened = true if didOpen was sent so caller knows preamble is cold)
    bool SyncDocument(const std::string& uri, const std::string& languageId,
                      const std::string& utf8Text, bool forceReopen,
                      int32_t& outVersion, bool& outJustOpened);
    void CloseDocument(const std::string& uri);

    // LSP requests (thread-safe, synchronous with timeout)
    bool RequestCompletion(const std::string& uri, uint32_t line0, uint32_t char0,
                           char triggerChar, int timeoutMs, JsonValue& outResult);
    void CancelInFlightCompletion();
    bool RequestSignatureHelp(const std::string& uri, uint32_t line0, uint32_t char0,
                              char triggerChar, int timeoutMs, JsonValue& outResult);

    // Diagnostics retrieval / wait
    uint64_t CurrentDiagSeq(const std::string& uri);
    bool WaitForDiagnostics(const std::string& uri, uint64_t minSeqExclusive,
                            int32_t minVersion, int timeoutMs, PublishedDiagnostics& outDiags);
    bool GetLatestDiagnostics(const std::string& uri, PublishedDiagnostics& outDiags);

    bool UsesUtf8Offsets() const { return usesUtf8Offsets_.load(); }

private:
    struct PendingRequest {
        std::mutex mu;
        std::condition_variable cv;
        bool done = false;
        bool ok = false;
        JsonValue result;
    };

    struct OpenDoc {
        int32_t version = 0;
        uint64_t contentHash = 0;
        std::string languageId;
    };

    bool StartProcessLocked(const std::wstring& compileCommandsDirW);
    void StopProcessLocked();
    bool SendMessageRaw(const JsonValue& msg);
    bool SendRequestSync(const std::string& method, JsonValue params, int timeoutMs,
                         JsonValue& outResult, std::atomic<int64_t>* trackReqId = nullptr);
    void SendNotification(const std::string& method, JsonValue params);
    void CancelRequest(int64_t reqId);

    void ReaderLoop();
    void StderrLoop();
    void HandleIncomingMessage(const JsonValue& msg);

    std::mutex procMu_;
    std::mutex writeMu_;
    HANDLE hJob_ = nullptr;
    HANDLE hProc_ = nullptr;
    HANDLE hStdinWrite_ = nullptr;
    HANDLE hStdoutRead_ = nullptr;
    HANDLE hStderrRead_ = nullptr;
    std::thread readerThread_;
    std::thread stderrThread_;
    std::atomic<bool> running_{ false };
    std::atomic<bool> usesUtf8Offsets_{ true };
    std::wstring currentCdbDir_;

    std::atomic<int64_t> nextId_{ 1 };
    std::atomic<int64_t> lastCompletionReqId_{ 0 };

    std::mutex pendingMu_;
    std::map<int64_t, std::shared_ptr<PendingRequest>> pending_;

    std::mutex docsMu_;
    std::map<std::string, OpenDoc> openDocs_;

    std::mutex diagMu_;
    std::condition_variable diagCv_;
    std::atomic<uint64_t> diagSeqCounter_{ 1 };
    std::map<std::string, PublishedDiagnostics> latestDiags_;
    DiagCallback diagCb_;
};

} // namespace fk
