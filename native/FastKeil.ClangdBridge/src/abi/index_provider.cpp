#include "index_provider.h"

#include "config.h"
#include "encoding.h"
#include "mini_json.h"

#include <wincrypt.h>
#include <vector>

namespace fk::abi {

namespace {

std::string HashFile(HANDLE file) {
    LARGE_INTEGER size{};
    if (!GetFileSizeEx(file, &size) || size.QuadPart <= 0 || size.QuadPart > 64 * 1024 * 1024) return {};
    std::vector<BYTE> bytes(static_cast<size_t>(size.QuadPart));
    DWORD count = 0;
    if (!ReadFile(file, bytes.data(), size.LowPart, &count, nullptr) || count != size.LowPart) return {};
    BYTE hash[32]{};
    DWORD length = sizeof(hash);
    if (!CryptHashCertificate2(L"SHA256", 0, nullptr, bytes.data(), count, hash, &length)) return {};
    constexpr char hex[] = "0123456789ABCDEF";
    std::string result;
    for (auto byte : hash) {
        result += hex[byte >> 4];
        result += hex[byte & 15];
    }
    return result;
}

bool Allowed(std::string_view manifest, std::string_view profile,
             const std::wstring& filename, const std::string& digest) {
    JsonValue root;
    if (digest.empty() || !JsonValue::Parse(manifest, root)) return false;
    auto versions = root.Get("versions");
    if (!versions) return false;
    for (const auto& version : versions->arrVal) {
        auto abi = version.Get("abiProfile");
        auto targets = version.Get("targets");
        if (!abi || abi->AsString() != profile || !targets) continue;
        for (const auto& target : targets->arrVal) {
            auto path = target.Get("backupRelativePath");
            auto hash = target.Get("sha256");
            if (!path || !hash || hash->AsString() != digest) continue;
            auto full = Utf8ToWide(path->AsString());
            if (_wcsicmp(full.c_str() + (full.find_last_of(L"\\/") + 1), filename.c_str()) == 0) return true;
        }
    }
    return false;
}

} // namespace

HMODULE LoadIndexProvider(HMODULE self, std::string_view profile, std::string_view manifest) {
    wchar_t path[4096]{};
    auto n = GetModuleFileNameW(self, path, static_cast<DWORD>(std::size(path)));
    if (!n || n >= std::size(path)) return nullptr;
    std::wstring dir(path, n);
    auto slash = dir.find_last_of(L"\\/");
    if (slash == std::wstring::npos) return nullptr;
    const auto name = dir.substr(slash + 1);
    if (_wcsicmp(name.c_str(), L"UVAC.dll") && _wcsicmp(name.c_str(), L"UvClang.dll")) return nullptr;
    const auto backup = name.substr(0, name.size() - 4) + L".Original.dll";
    const auto full = dir.substr(0, slash + 1) + backup;
    HANDLE file = CreateFileW(full.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING, 0, nullptr);
    if (file == INVALID_HANDLE_VALUE) return nullptr;
    HMODULE dll = nullptr;
    if (Allowed(manifest, profile, backup, HashFile(file))) {
        dll = LoadLibraryExW(full.c_str(), nullptr, LOAD_LIBRARY_SEARCH_DLL_LOAD_DIR | LOAD_LIBRARY_SEARCH_DEFAULT_DIRS);
    }
    CloseHandle(file);
    if (!dll) {
        LogMsg(1, "Original index provider unavailable or not verified: %s", WideToUtf8(full).c_str());
        return nullptr;
    }
    for (auto fn : {"InitDll", "FuncAvail", "openPrj", "closePrj", "populatePrj", "updateDep",
                    "createDirtyTransUnits", "refreshIndexer", "getBrowseInfo", "getIndexCont", "Remove"}) {
        if (!GetProcAddress(dll, fn)) {
            FreeLibrary(dll);
            return nullptr;
        }
    }
    return dll;
}

} // namespace fk::abi
