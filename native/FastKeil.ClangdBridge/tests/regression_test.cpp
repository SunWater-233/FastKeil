#include "clangd_client.h"
#include "config.h"
#include "encoding.h"
#include "keil_abi_v543.h"
#include "scintilla_bridge.h"

#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <fcntl.h>
#include <io.h>
#include <thread>

using namespace fk;
using namespace fk::abi::v543;

namespace {

#define CHECK(expr) do { if (!(expr)) { \
    std::fprintf(stderr, "FAIL line %d: %s\n", __LINE__, #expr); std::_Exit(1); \
} } while (false)

HANDLE entered, resume, callback;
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
            Send(std::move(notification));
        }
        if (!req.Get("id")) continue;
        JsonValue response, result;
        response["id"] = *req.Get("id");
        if (method == "initialize") result["capabilities"] = JsonValue::Object();
        if (method == "textDocument/completion" || method == "textDocument/signatureHelp") {
            if (doc->Get("uri")->AsString() == "file:///crash.c") return 0;
            if (text == "hold_completion") BlockUntilReleased();
            JsonValue item;
            item["label"] = text == "hold_completion" ? "old_result" : "new_result";
            result["items"].Push(std::move(item));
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

void EngineTests() {
    auto dll = LoadLibraryW(L"FastKeil.ClangdBridge.dll");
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
        if (kind == 7) syntax(file, &files);
        else CHECK(complete(file, &files));
    };
    auto releaseAndCheck = [&] {
        SetEvent(resume);
        CHECK(WaitForSingleObject(callback, 5000) == WAIT_OBJECT_0);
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
    CHECK(init(2, nullptr, nullptr, nullptr));
    FreeLibrary(dll);
    CloseHandle(callback);
}

} // namespace

int main(int argc, char**) {
    if (argc > 1) return Serve();
    SetupEvents(false);
    wchar_t exe[4096]{};
    CHECK(GetModuleFileNameW(nullptr, exe, static_cast<DWORD>(std::size(exe))));
    CHECK(SetEnvironmentVariableW(L"FASTKEIL_CLANGD_PATH", exe));
    ConfigManager::Instance().Initialize(nullptr);
    const std::wstring a = L"c:\\one\\main.c", b = L"c:\\two\\main.c";
    CHECK(sci::ResolveEditorKey(L"main.c", L"", {a, b}).empty());
    CHECK(sci::ResolveEditorKey(L"C:\\Two\\main.c", a, {a, b}) == b);
    CHECK(sci::ResolveEditorKey(L"main.c", b, {a, b}) == b);
    CHECK(sci::ResolveEditorKey(L"main.c", L"", {a, a}) == a);
    CHECK(sci::ResolveEditorKey(L"other.c", a, {a, b}).empty());
    std::puts("[PASS] Editor binding, full paths and ambiguous duplicate names");
    ClientTests();
    EngineTests();
    CloseHandle(entered);
    CloseHandle(resume);
    return 0;
}
