#include "clangd_client.h"
#include "config.h"
#include "encoding.h"
#include "keil_abi_v543.h"
#include "scintilla_bridge.h"
#include "ui_dispatcher.h"
#include "ui_wait.h"

#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <fcntl.h>
#include <functional>
#include <io.h>
#include <thread>

using namespace fk;
using namespace fk::abi::v543;

namespace {

#define CHECK(expr) do { if (!(expr)) { \
    std::fprintf(stderr, "FAIL line %d: %s\n", __LINE__, #expr); std::_Exit(1); \
} } while (false)

HANDLE entered, resume, callback;
const DWORD uiThread = GetCurrentThreadId();
std::function<void(TUData*)> inCallback;
std::atomic<bool> blocked{false};
std::atomic<int> calls{0};
std::string lastList;

void SetupEvents(bool child) {
    char name[100]{};
    if (!child) {
        std::snprintf(name, sizeof(name), "Local\\FastKeilTest%lu", GetCurrentProcessId());
        SetEnvironmentVariableA("FASTKEIL_TEST_EVENT", name);
    } else {
        CHECK(GetEnvironmentVariableA("FASTKEIL_TEST_EVENT", name, sizeof(name)));
    }
    entered = CreateEventA(nullptr, FALSE, FALSE, name);
    resume = CreateEventA(nullptr, FALSE, FALSE, (std::string(name) + "Resume").c_str());
    CHECK(entered && resume);
}

void Send(JsonValue msg) {
    msg["jsonrpc"] = "2.0";
    const auto body = msg.Dump();
    std::printf("Content-Length: %zu\r\n\r\n%s", body.size(), body.c_str());
    std::fflush(stdout);
}

void BlockUntilReleased() {
    SetEvent(entered);
    CHECK(WaitForSingleObject(resume, 10000) == WAIT_OBJECT_0);
}

// Child process: serve just enough LSP to force ordering that is hard to
// reproduce reliably with a warm clangd, including a late cancelled reply.
int Serve() {
    SetupEvents(true);
    if (GetEnvironmentVariableW(L"FASTKEIL_TEST_FAIL_INIT", nullptr, 0)) return 1;
    _setmode(_fileno(stdin), _O_BINARY);
    _setmode(_fileno(stdout), _O_BINARY);
    char line[128];
    int64_t lastVersion = 0;
    bool inOrder = true;
    std::string text;
    while (std::fgets(line, sizeof(line), stdin)) {
        size_t size = 0;
        CHECK(std::sscanf(line, "Content-Length: %zu", &size) == 1);
        CHECK(std::fgets(line, sizeof(line), stdin));
        std::string body(size, '\0');
        CHECK(std::fread(body.data(), 1, size, stdin) == size);
        JsonValue req;
        CHECK(JsonValue::Parse(body, req));
        const auto& method = req.Get("method")->AsString();
        if (method == "exit") return 0;
        auto params = req.Get("params");
        auto doc = params ? params->Get("textDocument") : nullptr;
        if (method == "textDocument/didOpen" || method == "textDocument/didChange") {
            auto version = doc->Get("version")->AsInt();
            inOrder &= version > lastVersion;
            lastVersion = version;
            text = doc->Get("text") ? doc->Get("text")->AsString()
                                    : params->Get("contentChanges")->arrVal[0].Get("text")->AsString();
            if (text == "hold_diagnostics") BlockUntilReleased();
            JsonValue notification;
            notification["method"] = "textDocument/publishDiagnostics";
            notification["params"]["uri"] = *doc->Get("uri");
            notification["params"]["version"] = version;
            notification["params"]["diagnostics"] = JsonValue::Array();
            if (text == "broken") {
                JsonValue error;
                error["message"] = "bad input";
                error["severity"] = 1;
                notification["params"]["diagnostics"].Push(std::move(error));
            }
            Send(std::move(notification));
        }
        if (!req.Get("id")) continue;
        JsonValue response, result;
        response["id"] = *req.Get("id");
        if (method == "initialize") result["capabilities"] = JsonValue::Object();
        if (method == "textDocument/completion" || method == "textDocument/signatureHelp") {
            if (doc->Get("uri")->AsString() == "file:///crash.c") return 0;
            if (text == "hold_completion") BlockUntilReleased();
            if (method == "textDocument/signatureHelp") {
                JsonValue sig, param;
                sig["label"] = "apply(int value) -> int";
                param["label"] = "int value";
                sig["parameters"].Push(std::move(param));
                result["signatures"].Push(std::move(sig));
            }
            JsonValue item;
            item["label"] = text == "hold_completion" ? "old_result" : "new_result";
            if (text != "empty") result["items"].Push(std::move(item));
            result["lastVersion"] = lastVersion;
            result["ordered"] = inOrder;
        }
        response["result"] = std::move(result);
        Send(std::move(response));
    }
    return 0;
}

int __cdecl OnCallback(int msg, void* raw) {
    auto* tu = static_cast<TUData*>(raw);
    CHECK(msg == 0x4c || msg == 0x49);
    if (GetCurrentThreadId() != uiThread) {
        // Bound the simulated synchronous host wait so the old bridge
        // releases gate even when the UI is stuck in CreateTransUnit.
        SetEvent(entered);
        CHECK(PostThreadMessageW(uiThread, WM_NULL, 0, 0));
        blocked = WaitForSingleObject(resume, 1500) != WAIT_OBJECT_0;
        SetEvent(callback);
        return 1;
    }
    CHECK(msg == ((tu->actionKind == 7 || tu->actionKind == 8) ? 0x49 : 0x4c));
    if (inCallback) inCallback(tu);
    lastList = tu->completionList;
    ++calls;
    SetEvent(callback);
    return 1;
}

void ClientTests() {
    ClangdClient client;
    bool started = false;
    CHECK(client.EnsureStarted(L"", started) && started);
    JsonValue output;
    CHECK(!client.RequestCompletion("file:///crash.c", 0, 0, 0, 3000, output));
    CHECK(client.EnsureStarted(L"", started) && started);
    const std::string uri = "file:///test.c";
    CHECK(client.RequestCompletion(uri, 0, 0, 0, 3000, output));
    CHECK(output.Get("items") && output.Get("items")->arrVal.size() == 1);
    std::puts("[PASS] EOF, restart, handshake and completion");

    int32_t version;
    bool opened;
    PublishedDiagnostics pd;
    CHECK(client.SyncDocument(uri, "c", "first", false, version, opened) && opened);
    CHECK(client.WaitForDiagnostics(uri, 0, version, 3000, pd));
    CHECK(!client.WaitForDiagnostics(uri, pd.seq, version, 10, pd));
    CHECK(!client.WaitForDiagnostics(uri, 0, version + 1, 10, pd));
    const int32_t oldVersion = version;
    CHECK(client.SyncDocument(uri, "c", "hold_diagnostics", false, version, opened));
    CHECK(WaitForSingleObject(entered, 5000) == WAIT_OBJECT_0);
    client.CloseDocument(uri);
    CHECK(!client.GetLatestDiagnostics(uri, pd));
    CHECK(client.SyncDocument(uri, "c", "fixed", false, version, opened) && opened);
    CHECK(version > oldVersion + 1);
    SetEvent(resume);
    CHECK(client.WaitForDiagnostics(uri, 0, version, 3000, pd) && pd.version == version);
    std::puts("[PASS] Late diagnostic, close/reopen, exact version and timeout");

    auto edit = [&](char fill) {
        for (int i = 0; i < 20; ++i) {
            int32_t v;
            bool openedNow;
            std::string contents(fill == 'a' ? 64000 : 10, fill);
            contents += std::to_string(i);
            CHECK(client.SyncDocument(uri, "c", contents, false, v, openedNow));
        }
    };
    std::thread a(edit, 'a'), b(edit, 'b');
    a.join();
    b.join();
    CHECK(client.RequestCompletion(uri, 0, 0, 0, 3000, output));
    CHECK(output.Get("ordered")->boolVal && output.Get("lastVersion")->AsInt() == version + 40);
    client.Shutdown();
    CHECK(!client.GetLatestDiagnostics(uri, pd));
    std::puts("[PASS] Concurrent document writes arrive in version order");
}

// Hold the wakeup in the UI queue until a second action invalidates the result.
HWND WaitQueued(HWND target = nullptr) {
    MSG msg{};
    const auto end = GetTickCount64() + 5000;
    while (!PeekMessageW(&msg, target, WM_APP, 0xbfff, PM_NOREMOVE)) {
        CHECK(GetTickCount64() < end);
        Sleep(1);
    }
    CHECK(msg.hwnd && !msg.wParam && !msg.lParam);
    return msg.hwnd;
}

void DispatcherTests() {
    UiDispatcher ui;
    CHECK(ui.Open());
    auto data = std::make_shared<int>(1);
    auto never = [data] { CHECK(false); };
    // Exhaust only this test thread's posted-message quota to force a real
    // PostMessage failure. No test-only switches in the production DLL.
    while (PostThreadMessageW(uiThread, WM_NULL, 0, 0)) {}
    CHECK(GetLastError() == ERROR_NOT_ENOUGH_QUOTA);
    CHECK(!ui.Post(1, {}, never));
    CHECK(data.use_count() == 2);
    MSG msg{};
    while (PeekMessageW(&msg, nullptr, 0, 0, PM_REMOVE)) {}
    CHECK(ui.Post(1, {}, never));
    CHECK(DestroyWindow(WaitQueued()));
    CHECK(!ui.Post(1, {}, never) && data.use_count() == 2);
    ui.Close();
    CHECK(ui.Open() && ui.Post(2, {}, never));
    auto window = WaitQueued();
    std::thread stop([&] { ui.Close(); });
    CHECK(WaitForSingleObject(stop.native_handle(), 2000) == WAIT_OBJECT_0);
    stop.join();
    CHECK(data.use_count() == 2);
    CHECK(PumpUntil(std::chrono::seconds(2), [&] { return !IsWindow(window); }));
    CHECK(ui.Open());
    ui.Close();
    std::puts("[PASS] Full queue, destroyed window, asynchronous close and restart");
}

void EngineTests() {
    // Isolate the two actual DLL instances from the installation and each other.
    wchar_t source[4096]{}, temp[4096]{};
    auto bridge = LoadLibraryW(L"FastKeil.ClangdBridge.dll");
    CHECK(bridge && GetModuleFileNameW(bridge, source, 4096));
    CHECK(FreeLibrary(bridge));
    CHECK(GetTempPathW(4096, temp));
    auto dir = std::wstring(temp) + L"FastKeilDual" + std::to_wstring(GetCurrentProcessId());
    CHECK(CreateDirectoryW(dir.c_str(), nullptr));
    auto ac5 = dir + L"\\UVAC.dll", ac6 = dir + L"\\UvClang.dll";
    CHECK(CopyFileW(source, ac5.c_str(), TRUE) && CopyFileW(source, ac6.c_str(), TRUE));
    auto dll = LoadLibraryW(ac5.c_str());
    CHECK(dll);
    using Init = int(__cdecl*)(int, const char*, const char*, const char*);
    using Create = TUData*(__cdecl*)(int, const char*, const char*);
    using Complete = const char*(__cdecl*)(const char*, const void*);
    using Syntax = void(__cdecl*)(const char*, const void*);
    using Close = void(__cdecl*)(const char*);
    auto init = reinterpret_cast<Init>(GetProcAddress(dll, "InitDll"));
    auto create = reinterpret_cast<Create>(GetProcAddress(dll, "CreateTransUnit"));
    auto complete = reinterpret_cast<Complete>(GetProcAddress(dll, "GetCodeCompletion"));
    auto syntax = reinterpret_cast<Syntax>(GetProcAddress(dll, "CheckSyntax"));
    auto removeFile = reinterpret_cast<Close>(GetProcAddress(dll, "Remove"));
    auto close = reinterpret_cast<Close>(GetProcAddress(dll, "closePrj"));
    CHECK(init && create && complete && syntax && removeFile && close);
    CHECK(init(1, nullptr, nullptr, nullptr));
    callback = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    const char* project = "test.uvprojx";
    const char* file = "main.c";
    auto submit = [&](int kind, std::string text) {
        auto tu = create(kind, file, project);
        CHECK(tu);
        tu->callback = OnCallback;
        tu->line = tu->column = 1;
        std::vector<UvUnsavedFile> files{{file, text.data(), static_cast<uint32_t>(text.size()), 0, {}}};
        if (kind == 7 || kind == 8) syntax(file, &files);
        else CHECK(complete(file, &files));
        return tu;
    };
    auto waitCallback = [&] {
        CHECK(PumpUntil(std::chrono::seconds(5), [] {
            return WaitForSingleObject(callback, 0) == WAIT_OBJECT_0;
        }));
    };
    bool reentered = false;
    inCallback = [&](TUData* tu) {
        CHECK(tu->calltipResult == "apply(int value) -> int");
        CHECK(tu->calltipHighlightStart == 6 && tu->calltipHighlightEnd == 15);
        const char* original = tu->calltipResult.data();
        // A separate thread must be able to take both the ABI mutex and gate.
        std::thread probe([&] {
            CHECK(WaitForSingleObject(tu->hMutex, 1000) == WAIT_OBJECT_0);
            ReleaseMutex(tu->hMutex);
            auto next = create(1, file, project);
            CHECK(next && next != tu);
        });
        CHECK(WaitForSingleObject(probe.native_handle(), 2000) == WAIT_OBJECT_0);
        probe.join();
        // Also reenter on the UI and make the worker start a new query before
        // returning. Even a worker that dropped gate but waited for UI fails.
        submit(1, "hold_completion");
        CHECK(WaitForSingleObject(entered, 5000) == WAIT_OBJECT_0);
        removeFile(file);
        SetEvent(resume);
        CHECK(tu->calltipResult.data() == original && tu->calltipResult == "apply(int value) -> int");
        CHECK(tu->actionKind == 4 && tu->calltipHighlightStart == 6);
        reentered = true;
    };
    submit(4, "signature");
    CHECK(PumpUntil(std::chrono::seconds(5), [&] {
        return reentered || WaitForSingleObject(entered, 0) == WAIT_OBJECT_0;
    }));
    if (!reentered) {
        const auto start = GetTickCount64();
        CHECK(create(1, file, project));
        std::fprintf(stderr, "Worker callback blocked UI reset for %llu ms\n", GetTickCount64() - start);
        SetEvent(resume);
    }
    waitCallback();
    CHECK(!blocked && reentered && calls == 1);
    inCallback = {};
    calls = 0;
    std::puts("[PASS] UI signature callback, synchronous reset/remove and stable ABI data");

    auto releaseAndCheck = [&] {
        SetEvent(resume);
        waitCallback();
        CHECK(lastList == "new_result" && calls == 1);
        calls = 0;
    };
    for (int kind : {1, 4}) {
        submit(kind, "hold_completion");
        CHECK(WaitForSingleObject(entered, 5000) == WAIT_OBJECT_0);
        submit(1, "fresh");
        releaseAndCheck();
    }
    std::puts("[PASS] Superseded completion and signature replies cannot publish through a reused TU");
    for (int kind : {1, 7}) {
        submit(kind, kind == 7 ? "hold_diagnostics" : "hold_completion");
        CHECK(WaitForSingleObject(entered, 5000) == WAIT_OBJECT_0);
        removeFile(file);
        submit(1, "fresh");
        releaseAndCheck();
    }
    for (int kind : {1, 7}) {
        submit(kind, kind == 7 ? "hold_diagnostics" : "hold_completion");
        CHECK(WaitForSingleObject(entered, 5000) == WAIT_OBJECT_0);
        close(project);
        submit(1, "fresh");
        releaseAndCheck();
    }
    std::puts("[PASS] Remove and closePrj suppress in-flight completion and syntax callbacks");
    for (int kind : {5, 10, 7, 8}) {
        submit(kind, kind == 7 || kind == 8 ? "broken" : "signature");
        WaitQueued();
        CHECK(calls == 0);
        if (kind == 5) removeFile(file);
        if (kind == 7) close(project);
        if (kind == 8) CHECK(create(kind, file, "other.uvprojx"));
        submit(1, "fresh");
        waitCallback();
        CHECK(calls == 1 && lastList == "new_result");
        calls = 0;
    }
    std::puts("[PASS] Queued results discarded on reset, same-name reopen and project change");

    auto diag = submit(7, "broken");
    HWND first = WaitQueued();
    auto cc = submit(1, "empty");
    CHECK(PumpUntil(std::chrono::seconds(5), [] { return calls == 2; }));
    CHECK(diag->diagMap.size() == 1 && cc->completionList.empty() && !cc->hasError);
    ResetEvent(callback);
    calls = 0;
    diag = submit(8, "fixed");
    waitCallback();
    CHECK(calls == 1 && diag->diagMap.empty() && diag->diagMap2.size() == 1);
    calls = 0;
    std::puts("[PASS] Independent completion and diagnostic generations, empty list and clear");

    auto noop = submit(6, "noop");
    waitCallback();
    CHECK(calls == 1 && !noop->hasError);
    calls = 0;
    auto second = LoadLibraryW(ac6.c_str());
    CHECK(second && second != dll);
    auto init2 = reinterpret_cast<Init>(GetProcAddress(second, "InitDll"));
    auto create2 = reinterpret_cast<Create>(GetProcAddress(second, "CreateTransUnit"));
    auto complete2 = reinterpret_cast<Complete>(GetProcAddress(second, "GetCodeCompletion"));
    CHECK(init2 && create2 && complete2 && init2(1, nullptr, nullptr, nullptr));
    auto other = create2(1, file, "second.uvprojx");
    CHECK(other);
    other->callback = OnCallback;
    other->line = other->column = 1;
    CHECK(complete2(file, nullptr));
    HWND secondWindow = WaitQueued();
    CHECK(secondWindow != first);
    auto sig = submit(10, "signature");
    WaitQueued(first);
    CHECK(init2(2, nullptr, nullptr, nullptr));
    CHECK(!IsWindow(secondWindow) && FreeLibrary(second));
    CHECK(!GetModuleHandleW(ac6.c_str()));
    waitCallback();
    CHECK(calls == 1 && sig->calltipHighlightStart == 6);
    calls = 0;
    std::puts("[PASS] Dual DLLs, unload with a queued result leaves other instance active");

    inCallback = [&](TUData* tu) {
        CHECK(init(2, nullptr, nullptr, nullptr));
        CHECK(!IsWindow(first) && tu->calltipResult == "apply(int value) -> int");
    };
    submit(5, "signature");
    waitCallback();
    inCallback = {};
    CHECK(calls == 1 && init(1, nullptr, nullptr, nullptr));
    calls = 0;
    CHECK(SetEnvironmentVariableW(L"FASTKEIL_TEST_FAIL_INIT", L"1"));
    for (int kind : {1, 7}) {
        auto failed = submit(kind, "init_failure");
        waitCallback();
        CHECK(calls == 1 && failed->hasError && failed->diagMap.empty());
        calls = 0;
    }
    CHECK(SetEnvironmentVariableW(L"FASTKEIL_TEST_FAIL_INIT", nullptr));
    std::puts("[PASS] No-op completion and failed clangd startup notify on UI");
    submit(1, "fresh");
    WaitQueued();
    CHECK(init(2, nullptr, nullptr, nullptr));
    CHECK(FreeLibrary(dll) && !GetModuleHandleW(ac5.c_str()));
    MSG msg{};
    while (PeekMessageW(&msg, nullptr, 0, 0, PM_REMOVE)) DispatchMessageW(&msg);
    CHECK(calls == 0);
    CHECK(DeleteFileW(ac5.c_str()) && DeleteFileW(ac6.c_str()));
    CHECK(RemoveDirectoryW(dir.c_str()));
    CloseHandle(callback);
    std::puts("[PASS] Shutdown inside callback, restart and unload before dispatch");
}

} // namespace

int main(int argc, char**) {
    if (argc > 1) return Serve();
    SetupEvents(false);
    wchar_t exe[4096]{};
    CHECK(GetModuleFileNameW(nullptr, exe, static_cast<DWORD>(std::size(exe))));
    CHECK(SetEnvironmentVariableW(L"FASTKEIL_CLANGD_PATH", exe));
    ConfigManager::Instance().Initialize(nullptr);
    if (GetEnvironmentVariableW(L"FASTKEIL_TEST_NO_HOOKS", nullptr, 0)) {
        const auto& cfg = ConfigManager::Instance().Config();
        CHECK(cfg.abiProfile == "v533" && !cfg.autoRetriggerCompletion &&
              !cfg.autoFunctionParens && !cfg.snippetsEnabled);
    }
    const std::wstring a = L"c:\\one\\main.c", b = L"c:\\two\\main.c";
    CHECK(sci::ResolveEditorKey(L"main.c", L"", {a, b}).empty());
    CHECK(sci::ResolveEditorKey(L"C:\\Two\\main.c", a, {a, b}) == b);
    CHECK(sci::ResolveEditorKey(L"main.c", b, {a, b}) == b);
    CHECK(sci::ResolveEditorKey(L"main.c", L"", {a, a}) == a);
    CHECK(sci::ResolveEditorKey(L"other.c", a, {a, b}).empty());
    std::puts("[PASS] Editor binding, full paths and ambiguous duplicate names");
    ClientTests();
    DispatcherTests();
    EngineTests();
    CloseHandle(entered);
    CloseHandle(resume);
    return 0;
}
