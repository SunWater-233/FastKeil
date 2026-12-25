#include "abi_adapter.h"
#include "bridge_engine.h"
#include "config.h"
#include "encoding.h"
#include "keil_version.h"

#include <windows.h>
#include <memory>
#include <mutex>

namespace fk::abi {

namespace {

HMODULE g_selfModule = nullptr;
std::mutex g_resolveMu;
std::shared_ptr<IKeilAbiAdapter> g_resolvedAdapter;

std::shared_ptr<IKeilAbiAdapter> ResolveHostAdapterOnce() {
    std::lock_guard<std::mutex> lk(g_resolveMu);
    if (g_resolvedAdapter) return g_resolvedAdapter;

    ConfigManager::Instance().Initialize(g_selfModule);
    const auto& cfg = ConfigManager::Instance().Config();
    KeilHostInfo host = DetectCurrentHost();
    AbiProfileId profile = ResolveAbiProfile(host, cfg.abiProfile);

    LogMsg(1, "Host detection: exe='%s' isUv4=%d version='%s' override='%s' -> abi='%s'",
           WideToUtf8(host.hostExeNameLower).c_str(),
           host.isUv4Host ? 1 : 0,
           host.versionString.empty() ? "unknown" : host.versionString.c_str(),
           cfg.abiProfile.c_str(),
           AbiProfileName(profile));

    g_resolvedAdapter = CreateAbiAdapter(profile, host);
    return g_resolvedAdapter;
}

} // namespace

} // namespace fk::abi

BOOL APIENTRY DllMain(HMODULE hModule, DWORD ulReason, LPVOID) {
    if (ulReason == DLL_PROCESS_ATTACH) {
        fk::abi::g_selfModule = hModule;
        fk::BridgeEngine::Instance().SetSelfModule(hModule);
        DisableThreadLibraryCalls(hModule);
    }
    return TRUE;
}

extern "C" {

int __cdecl InitDll(int mode, const char* /*regKey*/, const char* /*licMapPath*/, const char* /*toolVariant*/) {
    if (mode == 2) {
        fk::BridgeEngine::Instance().Init(mode, nullptr);
        return 1;
    }
    auto adapter = fk::abi::ResolveHostAdapterOnce();
    return fk::BridgeEngine::Instance().Init(mode, std::move(adapter)) ? 1 : 0;
}

int __cdecl FuncAvail(int featureId) {
    return fk::BridgeEngine::Instance().IsFeatureAvailable(featureId) ? 1 : 0;
}

void* __cdecl CreateTransUnit(int actionKind, const char* filePath, const char* prjPath) {
    if (!fk::BridgeEngine::Instance().ActiveAdapter()) {
        auto adapter = fk::abi::ResolveHostAdapterOnce();
        if (!fk::BridgeEngine::Instance().Init(1, std::move(adapter))) {
            return nullptr;
        }
    }
    return fk::BridgeEngine::Instance().CreateOrGetTU(actionKind, filePath, prjPath);
}

const char* __cdecl GetCodeCompletion(const char* filePath, const void* unsavedFiles) {
    return fk::BridgeEngine::Instance().ScheduleCodeCompletion(filePath, unsavedFiles);
}

void __cdecl CheckSyntax(const char* filePath, const void* unsavedFiles) {
    fk::BridgeEngine::Instance().ScheduleCheckSyntax(filePath, unsavedFiles);
}

void __cdecl Remove(const char* filePath) {
    fk::BridgeEngine::Instance().RemoveFile(filePath);
}

void __cdecl updateDep(const char* /*filePath*/) {
    // clangd tracks header dependencies automatically via its preamble/VFS
}

void __cdecl openPrj(void* statusCb, int /*modeFlag*/, const char* prjPath,
                     const void* fileList, bool /*forceRebuild*/) {
    fk::BridgeEngine::Instance().RegisterProject(prjPath, fileList);
    fk::BridgeEngine::Instance().NotifyStatus(statusCb, "");
}

void __cdecl closePrj(const char* /*prjPath*/) {
}

void __cdecl populatePrj(const char* prjPath, const void* fileList) {
    fk::BridgeEngine::Instance().RegisterProject(prjPath, fileList);
}

int __cdecl createDirtyTransUnits(const char* /*prjPath*/,
                                  const void* /*dirtyFiles*/,
                                  const void* /*unsavedList*/) {
    return 0;
}

void __cdecl refreshIndexer(const char* prjPath, const void* files,
                            int /*modeFlag*/, bool /*immediate*/) {
    fk::BridgeEngine::Instance().RegisterProject(prjPath, files);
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
