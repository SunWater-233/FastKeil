#include "clangd_client.h"

#include "config.h"
#include "encoding.h"

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <cstring>

namespace fk {

ClangdClient::~ClangdClient() {
    ForceTerminateOnExit();
}

void ClangdClient::ForceTerminateOnExit() {
    running_.store(false);
    if (hJob_) {
        CloseHandle(hJob_); // JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE kills clangd immediately
        hJob_ = nullptr;
    }
    if (hStdinWrite_) { CloseHandle(hStdinWrite_); hStdinWrite_ = nullptr; }
    if (hStdoutRead_) { CloseHandle(hStdoutRead_); hStdoutRead_ = nullptr; }
    if (hStderrRead_) { CloseHandle(hStderrRead_); hStderrRead_ = nullptr; }
    if (hProc_) { CloseHandle(hProc_); hProc_ = nullptr; }
    if (readerThread_.joinable()) readerThread_.detach();
    if (stderrThread_.joinable()) stderrThread_.detach();
}

void ClangdClient::SetDiagnosticsCallback(DiagCallback cb) {
    std::lock_guard<std::mutex> lk(diagMu_);
    diagCb_ = std::move(cb);
}

bool ClangdClient::EnsureStarted(const std::wstring& compileCommandsDirW, bool& outJustStarted) {
    outJustStarted = false;
    std::lock_guard<std::mutex> lk(procMu_);
    if (running_.load() && hProc_ != nullptr) {
        DWORD exitCode = 0;
        if (GetExitCodeProcess(hProc_, &exitCode) && exitCode == STILL_ACTIVE) {
            if (!compileCommandsDirW.empty() && CanonicalKeyWide(compileCommandsDirW) != CanonicalKeyWide(currentCdbDir_)) {
                currentCdbDir_ = compileCommandsDirW;
                JsonValue settings = JsonValue::Object();
                settings["compilationDatabasePath"] = WideToUtf8(compileCommandsDirW);
                JsonValue params = JsonValue::Object();
                params["settings"] = std::move(settings);
                SendNotification("workspace/didChangeConfiguration", std::move(params));
            }
            return true;
        }
        LogMsg(1, "clangd process exited unexpectedly (code=%lu), restarting...", static_cast<unsigned long>(exitCode));
        StopProcessLocked();
    }
    bool ok = StartProcessLocked(compileCommandsDirW);
    outJustStarted = ok;
    return ok;
}

void ClangdClient::Shutdown() {
    std::lock_guard<std::mutex> lk(procMu_);
    if (!running_.load() && hProc_ == nullptr) return;
    if (running_.load()) {
        JsonValue dummy;
        SendRequestSync("shutdown", JsonValue(nullptr), 1000, dummy);
        SendNotification("exit", JsonValue(nullptr));
    }
    StopProcessLocked();
}

void ClangdClient::NotifyCompileCommandsChanged(const std::wstring& compileCommandsDirW) {
    if (!running_.load()) return;
    {
        std::lock_guard<std::mutex> lk(procMu_);
        currentCdbDir_ = compileCommandsDirW;
    }

    // 1. Update clangd compilationDatabasePath
    JsonValue settings = JsonValue::Object();
    settings["compilationDatabasePath"] = WideToUtf8(compileCommandsDirW);
    JsonValue cfgParams = JsonValue::Object();
    cfgParams["settings"] = std::move(settings);
    SendNotification("workspace/didChangeConfiguration", std::move(cfgParams));

    // 2. Notify watched file change on compile_commands.json
    std::wstring cdbFile = compileCommandsDirW + L"\\compile_commands.json";
    JsonValue change = JsonValue::Object();
    change["uri"] = PathWideToFileUri(cdbFile);
    change["type"] = 2; // Changed
    JsonValue changes = JsonValue::Array();
    changes.Push(std::move(change));
    JsonValue watchParams = JsonValue::Object();
    watchParams["changes"] = std::move(changes);
    SendNotification("workspace/didChangeWatchedFiles", std::move(watchParams));
}

bool ClangdClient::StartProcessLocked(const std::wstring& compileCommandsDirW) {
    const std::wstring& clangdExe = ConfigManager::Instance().Config().clangdPath;
    if (clangdExe.empty()) {
        LogMsg(1, "ERROR: clangd.exe not found! Set clangd_path in %%LOCALAPPDATA%%\\FastKeil\\clangd-bridge.ini or FASTKEIL_CLANGD_PATH.");
        return false;
    }

    SECURITY_ATTRIBUTES sa{};
    sa.nLength = sizeof(sa);
    sa.bInheritHandle = TRUE;

    HANDLE hInRead = nullptr, hInWrite = nullptr;
    HANDLE hOutRead = nullptr, hOutWrite = nullptr;
    HANDLE hErrRead = nullptr, hErrWrite = nullptr;

    if (!CreatePipe(&hInRead, &hInWrite, &sa, 0) ||
        !CreatePipe(&hOutRead, &hOutWrite, &sa, 0) ||
        !CreatePipe(&hErrRead, &hErrWrite, &sa, 0)) {
        LogMsg(1, "ERROR: CreatePipe failed (%lu)", static_cast<unsigned long>(GetLastError()));
        if (hInRead) CloseHandle(hInRead);
        if (hInWrite) CloseHandle(hInWrite);
        if (hOutRead) CloseHandle(hOutRead);
        if (hOutWrite) CloseHandle(hOutWrite);
        if (hErrRead) CloseHandle(hErrRead);
        if (hErrWrite) CloseHandle(hErrWrite);
        return false;
    }

    SetHandleInformation(hInWrite, HANDLE_FLAG_INHERIT, 0);
    SetHandleInformation(hOutRead, HANDLE_FLAG_INHERIT, 0);
    SetHandleInformation(hErrRead, HANDLE_FLAG_INHERIT, 0);

    std::wstring cmd = L"\"" + clangdExe + L"\""
        L" --pch-storage=memory"
        L" --header-insertion=never"
        L" --completion-style=bundled"
        L" --all-scopes-completion=false"
        L" --background-index"
        L" --clang-tidy=false"
        L" --limit-results=1000"
        L" --log=error";
    if (!compileCommandsDirW.empty()) {
        cmd += L" --compile-commands-dir=\"" + compileCommandsDirW + L"\"";
    }

    STARTUPINFOW si{};
    si.cb = sizeof(si);
    si.dwFlags = STARTF_USESTDHANDLES | STARTF_USESHOWWINDOW;
    si.wShowWindow = SW_HIDE;
    si.hStdInput = hInRead;
    si.hStdOutput = hOutWrite;
    si.hStdError = hErrWrite;

    PROCESS_INFORMATION pi{};
    std::vector<wchar_t> cmdBuf(cmd.begin(), cmd.end());
    cmdBuf.push_back(L'\0');

    BOOL ok = CreateProcessW(
        clangdExe.c_str(),
        cmdBuf.data(),
        nullptr, nullptr,
        TRUE,
        CREATE_NO_WINDOW | CREATE_SUSPENDED,
        nullptr,
        nullptr,
        &si,
        &pi);

    CloseHandle(hInRead);
    CloseHandle(hOutWrite);
    CloseHandle(hErrWrite);

    if (!ok) {
        LogMsg(1, "ERROR: CreateProcessW('%s') failed (%lu)",
               WideToUtf8(clangdExe).c_str(), static_cast<unsigned long>(GetLastError()));
        CloseHandle(hInWrite);
        CloseHandle(hOutRead);
        CloseHandle(hErrRead);
        return false;
    }

    // Bind to a kill-on-close Job Object so clangd never leaks if UV4.exe crashes
    hJob_ = CreateJobObjectW(nullptr, nullptr);
    if (hJob_) {
        JOBOBJECT_EXTENDED_LIMIT_INFORMATION jeli{};
        jeli.BasicLimitInformation.LimitFlags = JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE;
        SetInformationJobObject(hJob_, JobObjectExtendedLimitInformation, &jeli, sizeof(jeli));
        AssignProcessToJobObject(hJob_, pi.hProcess);
    }

    ResumeThread(pi.hThread);
    CloseHandle(pi.hThread);

    hProc_ = pi.hProcess;
    hStdinWrite_ = hInWrite;
    hStdoutRead_ = hOutRead;
    hStderrRead_ = hErrRead;
    currentCdbDir_ = compileCommandsDirW;
    running_.store(true);

    {
        std::lock_guard<std::mutex> dlk(docsMu_);
        openDocs_.clear();
    }

    readerThread_ = std::thread(&ClangdClient::ReaderLoop, this);
    stderrThread_ = std::thread(&ClangdClient::StderrLoop, this);

    LogMsg(1, "Started clangd (PID=%lu): %s", static_cast<unsigned long>(pi.dwProcessId), WideToUtf8(cmd).c_str());

    // LSP initialize handshake
    JsonValue initParams = JsonValue::Object();
    initParams["processId"] = static_cast<int64_t>(GetCurrentProcessId());
    initParams["rootUri"] = compileCommandsDirW.empty()
        ? JsonValue(nullptr)
        : JsonValue(PathWideToFileUri(compileCommandsDirW));

    JsonValue caps = JsonValue::Object();
    // Negotiate UTF-8 position encoding via standard LSP 3.17 capability
    JsonValue encArr = JsonValue::Array();
    encArr.Push("utf-8");
    JsonValue general = JsonValue::Object();
    general["positionEncodings"] = std::move(encArr);
    caps["general"] = std::move(general);

    JsonValue textDoc = JsonValue::Object();
    JsonValue completion = JsonValue::Object();
    JsonValue compItem = JsonValue::Object();
    // Enable snippetSupport so clangd includes C/C++ control-flow keyword patterns
    // (if/while/for/switch/do/else/case/default/break/continue/return/sizeof/...).
    // completion_service extracts bare identifiers and strips snippet placeholders.
    compItem["snippetSupport"] = true;
    completion["completionItem"] = std::move(compItem);
    textDoc["completion"] = std::move(completion);

    JsonValue sigHelp = JsonValue::Object();
    JsonValue sigInfo = JsonValue::Object();
    JsonValue paramInfo = JsonValue::Object();
    paramInfo["labelOffsetSupport"] = true;
    sigInfo["parameterInformation"] = std::move(paramInfo);
    sigHelp["signatureInformation"] = std::move(sigInfo);
    textDoc["signatureHelp"] = std::move(sigHelp);

    JsonValue pubDiag = JsonValue::Object();
    pubDiag["relatedInformation"] = true;
    pubDiag["versionSupport"] = true;
    textDoc["publishDiagnostics"] = std::move(pubDiag);

    caps["textDocument"] = std::move(textDoc);
    initParams["capabilities"] = std::move(caps);

    JsonValue initResult;
    if (!SendRequestSync("initialize", std::move(initParams), 10000, initResult)) {
        LogMsg(1, "ERROR: clangd initialize handshake failed/timed out");
        StopProcessLocked();
        return false;
    }

    bool utf8Ok = false;
    if (const JsonValue* oe = initResult.Get("offsetEncoding"); oe && oe->IsString() && oe->AsString() == "utf-8") {
        utf8Ok = true;
    }
    if (const JsonValue* sc = initResult.Get("capabilities")) {
        if (const JsonValue* pe = sc->Get("positionEncoding"); pe && pe->IsString() && pe->AsString() == "utf-8") {
            utf8Ok = true;
        }
    }
    usesUtf8Offsets_.store(utf8Ok);
    LogMsg(1, "clangd initialized (utf8Offsets=%d)", utf8Ok ? 1 : 0);

    SendNotification("initialized", JsonValue::Object());
    return true;
}

void ClangdClient::StopProcessLocked() {
    running_.store(false);

    if (hStdinWrite_) {
        CloseHandle(hStdinWrite_);
        hStdinWrite_ = nullptr;
    }
    if (hProc_) {
        if (WaitForSingleObject(hProc_, 500) == WAIT_TIMEOUT) {
            TerminateProcess(hProc_, 0);
        }
        CloseHandle(hProc_);
        hProc_ = nullptr;
    }
    if (hJob_) {
        CloseHandle(hJob_);
        hJob_ = nullptr;
    }
    if (hStdoutRead_) {
        CancelIoEx(hStdoutRead_, nullptr);
        CloseHandle(hStdoutRead_);
        hStdoutRead_ = nullptr;
    }
    if (hStderrRead_) {
        CancelIoEx(hStderrRead_, nullptr);
        CloseHandle(hStderrRead_);
        hStderrRead_ = nullptr;
    }

    if (readerThread_.joinable()) readerThread_.join();
    if (stderrThread_.joinable()) stderrThread_.join();

    // Wake up any waiters
    {
        std::lock_guard<std::mutex> plk(pendingMu_);
        for (auto& [id, req] : pending_) {
            std::lock_guard<std::mutex> rlk(req->mu);
            req->done = true;
            req->ok = false;
            req->cv.notify_all();
        }
        pending_.clear();
    }
    {
        std::lock_guard<std::mutex> dlk(docsMu_);
        openDocs_.clear();
    }
}

bool ClangdClient::SendMessageRaw(const JsonValue& msg) {
    std::string body = msg.Dump();
    char hdr[64];
    int hdrLen = std::snprintf(hdr, sizeof(hdr), "Content-Length: %zu\r\n\r\n", body.size());
    std::string frame;
    frame.reserve(static_cast<size_t>(hdrLen) + body.size());
    frame.append(hdr, static_cast<size_t>(hdrLen));
    frame.append(body);

    std::lock_guard<std::mutex> lk(writeMu_);
    if (!hStdinWrite_) return false;

    size_t total = 0;
    while (total < frame.size()) {
        DWORD written = 0;
        if (!WriteFile(hStdinWrite_, frame.data() + total,
                       static_cast<DWORD>(frame.size() - total), &written, nullptr) || written == 0) {
            return false;
        }
        total += written;
    }
    return true;
}

void ClangdClient::SendNotification(const std::string& method, JsonValue params) {
    JsonValue msg = JsonValue::Object();
    msg["jsonrpc"] = "2.0";
    msg["method"] = method;
    if (!params.IsNull()) msg["params"] = std::move(params);
    SendMessageRaw(msg);
}

void ClangdClient::CancelRequest(int64_t reqId) {
    if (reqId <= 0) return;
    JsonValue params = JsonValue::Object();
    params["id"] = reqId;
    SendNotification("$/cancelRequest", std::move(params));
}

bool ClangdClient::SendRequestSync(const std::string& method, JsonValue params, int timeoutMs,
                                   JsonValue& outResult, std::atomic<int64_t>* trackReqId) {
    if (!running_.load()) return false;
    int64_t id = nextId_.fetch_add(1);
    if (trackReqId) trackReqId->store(id);

    auto req = std::make_shared<PendingRequest>();
    {
        std::lock_guard<std::mutex> plk(pendingMu_);
        pending_[id] = req;
    }

    JsonValue msg = JsonValue::Object();
    msg["jsonrpc"] = "2.0";
    msg["id"] = id;
    msg["method"] = method;
    if (!params.IsNull()) msg["params"] = std::move(params);

    if (!SendMessageRaw(msg)) {
        if (trackReqId) {
            int64_t expected = id;
            trackReqId->compare_exchange_strong(expected, 0);
        }
        std::lock_guard<std::mutex> plk(pendingMu_);
        pending_.erase(id);
        return false;
    }

    std::unique_lock<std::mutex> rlk(req->mu);
    bool finished = req->cv.wait_for(rlk, std::chrono::milliseconds(timeoutMs), [&] { return req->done; });
    if (trackReqId) {
        int64_t expected = id;
        trackReqId->compare_exchange_strong(expected, 0);
    }
    if (!finished) {
        rlk.unlock();
        {
            std::lock_guard<std::mutex> plk(pendingMu_);
            pending_.erase(id);
        }
        CancelRequest(id);
        LogMsg(1, "LSP request '%s' (id=%lld) timed out after %d ms", method.c_str(), static_cast<long long>(id), timeoutMs);
        return false;
    }

    if (!req->ok) return false;
    outResult = std::move(req->result);
    return true;
}

bool ClangdClient::SyncDocument(const std::string& uri, const std::string& languageId,
                                const std::string& utf8Text, bool forceReopen,
                                int32_t& outVersion, bool& outJustOpened) {
    outJustOpened = false;
    uint64_t h = Fnv1a64(utf8Text);
    std::string docKey = NormalizeUriKey(uri);
    bool isOpen = false;
    int32_t newVer = 1;
    bool changed = false;

    {
        std::lock_guard<std::mutex> lk(docsMu_);
        auto it = openDocs_.find(docKey);
        if (it == openDocs_.end()) {
            OpenDoc d;
            d.version = 1;
            d.contentHash = h;
            d.languageId = languageId;
            openDocs_[docKey] = d;
            isOpen = false;
            newVer = 1;
            changed = true;
        } else if (forceReopen) {
            it->second.version += 1;
            it->second.contentHash = h;
            it->second.languageId = languageId;
            isOpen = true;
            newVer = it->second.version;
            changed = true;
        } else if (it->second.contentHash != h) {
            it->second.version += 1;
            it->second.contentHash = h;
            isOpen = true;
            newVer = it->second.version;
            changed = true;
        } else {
            outVersion = it->second.version;
            return false;
        }
    }

    outVersion = newVer;
    if (!changed) return false;

    if (isOpen && forceReopen) {
        JsonValue td = JsonValue::Object();
        td["uri"] = uri;
        JsonValue p = JsonValue::Object();
        p["textDocument"] = std::move(td);
        SendNotification("textDocument/didClose", std::move(p));
        isOpen = false;
    }

    if (!isOpen) {
        outJustOpened = true;
        JsonValue td = JsonValue::Object();
        td["uri"] = uri;
        td["languageId"] = languageId;
        td["version"] = newVer;
        td["text"] = utf8Text;
        JsonValue p = JsonValue::Object();
        p["textDocument"] = std::move(td);
        SendNotification("textDocument/didOpen", std::move(p));
    } else {
        JsonValue td = JsonValue::Object();
        td["uri"] = uri;
        td["version"] = newVer;
        JsonValue change = JsonValue::Object();
        change["text"] = utf8Text;
        JsonValue changes = JsonValue::Array();
        changes.Push(std::move(change));
        JsonValue p = JsonValue::Object();
        p["textDocument"] = std::move(td);
        p["contentChanges"] = std::move(changes);
        SendNotification("textDocument/didChange", std::move(p));
    }
    return true;
}

void ClangdClient::CloseDocument(const std::string& uri) {
    bool wasOpen = false;
    std::string docKey = NormalizeUriKey(uri);
    {
        std::lock_guard<std::mutex> lk(docsMu_);
        wasOpen = (openDocs_.erase(docKey) > 0);
    }
    if (wasOpen && running_.load()) {
        JsonValue td = JsonValue::Object();
        td["uri"] = uri;
        JsonValue p = JsonValue::Object();
        p["textDocument"] = std::move(td);
        SendNotification("textDocument/didClose", std::move(p));
    }
}

void ClangdClient::CancelInFlightCompletion() {
    int64_t prevId = lastCompletionReqId_.exchange(0);
    if (prevId > 0 && running_.load()) {
        CancelRequest(prevId);
    }
}

bool ClangdClient::RequestCompletion(const std::string& uri, uint32_t line0, uint32_t char0,
                                     char triggerChar, int timeoutMs, JsonValue& outResult) {
    CancelInFlightCompletion();

    JsonValue td = JsonValue::Object();
    td["uri"] = uri;
    JsonValue pos = JsonValue::Object();
    pos["line"] = line0;
    pos["character"] = char0;

    JsonValue ctx = JsonValue::Object();
    if (triggerChar == '.' || triggerChar == '>' || triggerChar == ':') {
        ctx["triggerKind"] = 2; // TriggerCharacter
        ctx["triggerCharacter"] = std::string(1, triggerChar);
    } else {
        ctx["triggerKind"] = 1; // Invoked
    }

    JsonValue params = JsonValue::Object();
    params["textDocument"] = std::move(td);
    params["position"] = std::move(pos);
    params["context"] = std::move(ctx);

    return SendRequestSync("textDocument/completion", std::move(params), timeoutMs, outResult, &lastCompletionReqId_);
}

bool ClangdClient::RequestSignatureHelp(const std::string& uri, uint32_t line0, uint32_t char0,
                                        char triggerChar, int timeoutMs, JsonValue& outResult) {
    JsonValue td = JsonValue::Object();
    td["uri"] = uri;
    JsonValue pos = JsonValue::Object();
    pos["line"] = line0;
    pos["character"] = char0;

    JsonValue ctx = JsonValue::Object();
    if (triggerChar == '(' || triggerChar == ',') {
        ctx["triggerKind"] = 2;
        ctx["triggerCharacter"] = std::string(1, triggerChar);
    } else {
        ctx["triggerKind"] = 1;
    }
    ctx["isRetrigger"] = false;

    JsonValue params = JsonValue::Object();
    params["textDocument"] = std::move(td);
    params["position"] = std::move(pos);
    params["context"] = std::move(ctx);

    return SendRequestSync("textDocument/signatureHelp", std::move(params), timeoutMs, outResult);
}

uint64_t ClangdClient::CurrentDiagSeq(const std::string& uri) {
    std::lock_guard<std::mutex> lk(diagMu_);
    auto it = latestDiags_.find(NormalizeUriKey(uri));
    return it == latestDiags_.end() ? 0 : it->second.seq;
}

bool ClangdClient::WaitForDiagnostics(const std::string& uri, uint64_t minSeqExclusive,
                                      int32_t minVersion, int timeoutMs, PublishedDiagnostics& outDiags) {
    std::string key = NormalizeUriKey(uri);
    std::unique_lock<std::mutex> lk(diagMu_);
    auto pred = [&] {
        auto it = latestDiags_.find(key);
        if (it == latestDiags_.end()) return false;
        if (minVersion > 0) {
            return it->second.version >= minVersion;
        }
        return it->second.seq > minSeqExclusive;
    };
    if (diagCv_.wait_for(lk, std::chrono::milliseconds(timeoutMs), pred)) {
        outDiags = latestDiags_[key];
        return true;
    }
    auto it = latestDiags_.find(key);
    if (it != latestDiags_.end()) {
        outDiags = it->second;
        return true;
    }
    return false;
}

bool ClangdClient::GetLatestDiagnostics(const std::string& uri, PublishedDiagnostics& outDiags) {
    std::lock_guard<std::mutex> lk(diagMu_);
    auto it = latestDiags_.find(NormalizeUriKey(uri));
    if (it == latestDiags_.end()) return false;
    outDiags = it->second;
    return true;
}

void ClangdClient::ReaderLoop() {
    std::string buf;
    buf.reserve(65536);
    char chunk[8192];

    while (running_.load()) {
        DWORD readBytes = 0;
        if (!ReadFile(hStdoutRead_, chunk, sizeof(chunk), &readBytes, nullptr) || readBytes == 0) {
            break;
        }
        buf.append(chunk, readBytes);

        while (true) {
            size_t hdrEnd = buf.find("\r\n\r\n");
            if (hdrEnd == std::string::npos) break;

            size_t contentLen = 0;
            bool foundLen = false;
            size_t linePos = 0;
            while (linePos < hdrEnd) {
                size_t nl = buf.find("\r\n", linePos);
                if (nl == std::string::npos || nl > hdrEnd) nl = hdrEnd;
                std::string_view hdrLine(buf.data() + linePos, nl - linePos);
                constexpr std::string_view kCL = "Content-Length:";
                if (hdrLine.size() >= kCL.size() && _strnicmp(hdrLine.data(), kCL.data(), kCL.size()) == 0) {
                    contentLen = static_cast<size_t>(std::strtoull(hdrLine.data() + kCL.size(), nullptr, 10));
                    foundLen = true;
                }
                linePos = nl + 2;
            }

            if (!foundLen) {
                buf.erase(0, hdrEnd + 4);
                continue;
            }

            size_t totalFrame = hdrEnd + 4 + contentLen;
            if (buf.size() < totalFrame) break;

            std::string_view payload(buf.data() + hdrEnd + 4, contentLen);
            JsonValue msg;
            if (JsonValue::Parse(payload, msg)) {
                HandleIncomingMessage(msg);
            } else {
                LogMsg(2, "Failed to parse JSON-RPC message (%zu bytes)", contentLen);
            }
            buf.erase(0, totalFrame);
        }
    }

    running_.store(false);
    // Wake all pending requests if clangd died
    std::lock_guard<std::mutex> plk(pendingMu_);
    for (auto& [id, req] : pending_) {
        std::lock_guard<std::mutex> rlk(req->mu);
        req->done = true;
        req->ok = false;
        req->cv.notify_all();
    }
    pending_.clear();
}

void ClangdClient::StderrLoop() {
    char chunk[2048];
    std::string lineBuf;
    while (running_.load()) {
        DWORD readBytes = 0;
        if (!ReadFile(hStderrRead_, chunk, sizeof(chunk), &readBytes, nullptr) || readBytes == 0) {
            break;
        }
        lineBuf.append(chunk, readBytes);
        size_t pos = 0;
        while (true) {
            size_t nl = lineBuf.find('\n', pos);
            if (nl == std::string::npos) break;
            std::string line = lineBuf.substr(pos, nl - pos);
            if (!line.empty() && line.back() == '\r') line.pop_back();
            if (!line.empty()) {
                LogMsg(2, "[clangd] %s", line.c_str());
            }
            pos = nl + 1;
        }
        if (pos > 0) lineBuf.erase(0, pos);
    }
}

void ClangdClient::HandleIncomingMessage(const JsonValue& msg) {
    const JsonValue* idVal = msg.Get("id");
    const JsonValue* methodVal = msg.Get("method");

    // 1. Response to one of our requests
    if (idVal && !methodVal) {
        int64_t id = idVal->AsInt(-1);
        std::shared_ptr<PendingRequest> req;
        {
            std::lock_guard<std::mutex> plk(pendingMu_);
            auto it = pending_.find(id);
            if (it != pending_.end()) {
                req = it->second;
                pending_.erase(it);
            }
        }
        if (req) {
            std::lock_guard<std::mutex> rlk(req->mu);
            if (const JsonValue* res = msg.Get("result")) {
                req->ok = true;
                req->result = *res;
            } else {
                req->ok = false;
                if (const JsonValue* err = msg.Get("error")) {
                    LogMsg(2, "LSP error (id=%lld): %s", static_cast<long long>(id), err->Dump().c_str());
                }
            }
            req->done = true;
            req->cv.notify_all();
        }
        return;
    }

    // 2. Notification from clangd
    if (methodVal && methodVal->IsString()) {
        const std::string& method = methodVal->AsString();
        if (method == "textDocument/publishDiagnostics") {
            const JsonValue* params = msg.Get("params");
            if (!params) return;
            const JsonValue* uriVal = params->Get("uri");
            const JsonValue* diagsVal = params->Get("diagnostics");
            if (!uriVal || !uriVal->IsString() || !diagsVal || !diagsVal->IsArray()) return;

            PublishedDiagnostics pd;
            pd.seq = diagSeqCounter_.fetch_add(1);
            pd.uri = uriVal->AsString();
            if (const JsonValue* ver = params->Get("version")) {
                pd.version = static_cast<int32_t>(ver->AsInt(-1));
            }
            for (const auto& d : diagsVal->arrVal) {
                LspDiag item;
                if (const JsonValue* sev = d.Get("severity")) {
                    item.severity = static_cast<int32_t>(sev->AsInt(1));
                }
                if (const JsonValue* m = d.Get("message")) {
                    item.message = m->AsString();
                }
                if (const JsonValue* c = d.Get("code")) {
                    item.code = c->IsString() ? c->AsString() : c->Dump();
                }
                if (const JsonValue* range = d.Get("range")) {
                    if (const JsonValue* st = range->Get("start")) {
                        item.startLine0 = static_cast<uint32_t>(st->Get("line") ? st->Get("line")->AsInt(0) : 0);
                        item.startChar0 = static_cast<uint32_t>(st->Get("character") ? st->Get("character")->AsInt(0) : 0);
                    }
                    if (const JsonValue* en = range->Get("end")) {
                        item.endLine0 = static_cast<uint32_t>(en->Get("line") ? en->Get("line")->AsInt(0) : 0);
                        item.endChar0 = static_cast<uint32_t>(en->Get("character") ? en->Get("character")->AsInt(0) : 0);
                    }
                }
                pd.items.push_back(std::move(item));
            }

            LogMsg(2, "publishDiagnostics uri='%s' ver=%d count=%zu",
                   pd.uri.c_str(), pd.version, pd.items.size());

            DiagCallback cbCopy;
            {
                std::lock_guard<std::mutex> lk(diagMu_);
                latestDiags_[NormalizeUriKey(pd.uri)] = pd;
                cbCopy = diagCb_;
            }
            diagCv_.notify_all();
            if (cbCopy) cbCopy(pd);
        }
    }
}

} // namespace fk
