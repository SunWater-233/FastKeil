#include "abi_adapter.h"
#include "bridge_engine.h"
#include "config.h"
#include "encoding.h"
#include "keil_version.h"
#include "index_provider.h"
#include "manifest.h"

#include <windows.h>
#include <memory>
#include <mutex>
#include <utility>

namespace fk::abi {

namespace {

HMODULE g_selfModule = nullptr;
// UV4 brackets project/index calls with InitDll and its matching shutdown.
HMODULE g_index = nullptr;

template<class Fn>
Fn IndexFunction(const char* name) {
    return g_index ? reinterpret_cast<Fn>(GetProcAddress(g_index, name)) : nullptr;
}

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

using fk::abi::IndexFunction;

extern "C" {

int __cdecl InitDll(int mode, const char* regKey, const char* licMapPath, const char* toolVariant) {
    if (mode == 2) {
        fk::BridgeEngine::Instance().Init(mode, nullptr);
        if (auto init = IndexFunction<decltype(&InitDll)>("InitDll")) {
            init(mode, regKey, licMapPath, toolVariant);
            FreeLibrary(std::exchange(fk::abi::g_index, nullptr));
        }
        return 1;
    }
    auto adapter = fk::abi::ResolveHostAdapterOnce();
    if (!fk::BridgeEngine::Instance().Init(mode, adapter)) return 0;
    if (!fk::abi::g_index) {
        auto index = fk::abi::LoadIndexProvider(fk::abi::g_selfModule, adapter->ProfileName(), kKeilManifest);
        if (index) {
            auto init = reinterpret_cast<decltype(&InitDll)>(GetProcAddress(index, "InitDll"));
            if (init(mode, regKey, licMapPath, toolVariant)) fk::abi::g_index = index;
            else FreeLibrary(index);
        }
    }
    return 1;
}

int __cdecl FuncAvail(int featureId) {
    if (fk::BridgeEngine::Instance().IsFeatureAvailable(featureId)) return 1;
    if (auto fn = IndexFunction<decltype(&FuncAvail)>("FuncAvail")) return fn(featureId);
    return 0;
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
    if (auto fn = IndexFunction<decltype(&Remove)>("Remove")) fn(filePath);
}

void __cdecl updateDep(const char* filePath) {
    if (auto fn = IndexFunction<decltype(&updateDep)>("updateDep")) fn(filePath);
}

void __cdecl openPrj(void* statusCb, int modeFlag, const char* prjPath,
                     const void* fileList, bool forceRebuild) {
    fk::BridgeEngine::Instance().RegisterProject(prjPath, fileList);
    if (auto fn = IndexFunction<decltype(&openPrj)>("openPrj"))
        fn(statusCb, modeFlag, prjPath, fileList, forceRebuild);
    else
        fk::BridgeEngine::Instance().NotifyStatus(statusCb, "");
}

void __cdecl closePrj(const char* prjPath) {
    fk::BridgeEngine::Instance().CloseProject(prjPath);
    if (auto fn = IndexFunction<decltype(&closePrj)>("closePrj")) fn(prjPath);
}

void __cdecl populatePrj(const char* prjPath, const void* fileList) {
    fk::BridgeEngine::Instance().RegisterProject(prjPath, fileList);
    if (auto fn = IndexFunction<decltype(&populatePrj)>("populatePrj")) fn(prjPath, fileList);
}

int __cdecl createDirtyTransUnits(const char* prjPath, const void* dirtyFiles, const void* unsavedList) {
    if (auto fn = IndexFunction<decltype(&createDirtyTransUnits)>("createDirtyTransUnits"))
        return fn(prjPath, dirtyFiles, unsavedList);
    return 0;
}

void __cdecl refreshIndexer(const char* prjPath, const void* files, int modeFlag, bool immediate) {
    fk::BridgeEngine::Instance().RegisterProject(prjPath, files);
    if (auto fn = IndexFunction<decltype(&refreshIndexer)>("refreshIndexer"))
        fn(prjPath, files, modeFlag, immediate);
}

void* __cdecl getBrowseInfo(int kind, const char* prjPath, const char* filePath,
                            int line, int col, const char* symbolName) {
    if (auto fn = IndexFunction<decltype(&getBrowseInfo)>("getBrowseInfo"))
        return fn(kind, prjPath, filePath, line, col, symbolName);
    return nullptr;
}

void* __cdecl getIndexCont(const char* prjPath) {
    if (auto fn = IndexFunction<decltype(&getIndexCont)>("getIndexCont")) return fn(prjPath);
    return nullptr;
}

} // extern "C"
