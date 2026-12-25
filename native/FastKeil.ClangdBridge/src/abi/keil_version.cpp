#include "keil_version.h"

#include <windows.h>
#include <cstdio>
#include <cwctype>
#include <vector>

namespace fk::abi {

namespace {

std::string ToLowerAscii(std::string_view s) {
    std::string out(s);
    for (char& c : out) {
        if (c >= 'A' && c <= 'Z') c = static_cast<char>(c - 'A' + 'a');
    }
    return out;
}

std::wstring ToLowerWide(std::wstring_view s) {
    std::wstring out(s);
    for (wchar_t& c : out) {
        c = static_cast<wchar_t>(std::towlower(c));
    }
    return out;
}

std::wstring BaseNameWide(std::wstring_view path) {
    size_t pos = path.find_last_of(L"\\/");
    return std::wstring(pos == std::wstring_view::npos ? path : path.substr(pos + 1));
}

} // namespace

bool QueryExecutableFileVersion(const std::wstring& exePath,
                                uint16_t& outMajor,
                                uint16_t& outMinor,
                                uint16_t& outBuild,
                                uint16_t& outRevision) {
    outMajor = outMinor = outBuild = outRevision = 0;
    if (exePath.empty()) return false;

    DWORD dummy = 0;
    DWORD infoSize = GetFileVersionInfoSizeW(exePath.c_str(), &dummy);
    if (infoSize == 0) return false;

    std::vector<BYTE> buf(infoSize);
    if (!GetFileVersionInfoW(exePath.c_str(), 0, infoSize, buf.data())) return false;

    VS_FIXEDFILEINFO* ffi = nullptr;
    UINT ffiLen = 0;
    if (!VerQueryValueW(buf.data(), L"\\", reinterpret_cast<LPVOID*>(&ffi), &ffiLen) ||
        !ffi || ffiLen < sizeof(VS_FIXEDFILEINFO)) {
        return false;
    }

    outMajor = HIWORD(ffi->dwFileVersionMS);
    outMinor = LOWORD(ffi->dwFileVersionMS);
    outBuild = HIWORD(ffi->dwFileVersionLS);
    outRevision = LOWORD(ffi->dwFileVersionLS);
    return true;
}

KeilHostInfo DetectCurrentHost() {
    KeilHostInfo info;
    wchar_t pathBuf[MAX_PATH * 4]{};
    DWORD len = GetModuleFileNameW(nullptr, pathBuf, static_cast<DWORD>(std::size(pathBuf)));
    if (len > 0 && len < std::size(pathBuf)) {
        info.hostExePath.assign(pathBuf, len);
        info.hostExeNameLower = ToLowerWide(BaseNameWide(info.hostExePath));
        info.isUv4Host = (info.hostExeNameLower == L"uv4.exe");

        if (QueryExecutableFileVersion(info.hostExePath, info.major, info.minor, info.build, info.revision)) {
            info.hasFileVersion = true;
            char verBuf[64]{};
            std::snprintf(verBuf, sizeof(verBuf), "%u.%u.%u.%u",
                          info.major, info.minor, info.build, info.revision);
            info.versionString = verBuf;
        }
    }
    return info;
}

AbiProfileId ResolveAbiProfile(const KeilHostInfo& host, std::string_view overrideName) {
    std::string ov = ToLowerAscii(overrideName);
    if (!ov.empty() && ov != "auto") {
        if (ov == "v533" || ov == "533" || ov == "5.33") {
            return AbiProfileId::V533;
        }
        if (ov == "v543" || ov == "543" || ov == "5.43") {
            return AbiProfileId::V543;
        }
        if (ov == "unsupported" || ov == "noop" || ov == "disabled") {
            return AbiProfileId::Unsupported;
        }
    }

    // Non-UV4 hosts (e.g. bridge_test.exe) default to the primary reference ABI profile.
    if (!host.isUv4Host) {
        return AbiProfileId::V543;
    }

    if (host.hasFileVersion) {
        // Verified Keil MDK versions:
        if (host.major == 5 && host.minor == 33) {
            return AbiProfileId::V533;
        }
        if (host.major == 5 && host.minor == 43) {
            return AbiProfileId::V543;
        }
    }

    // Unknown or unverified UV4.exe version: fail safely instead of corrupting UV4 memory.
    return AbiProfileId::Unsupported;
}

const char* AbiProfileName(AbiProfileId id) {
    switch (id) {
        case AbiProfileId::V533:        return "v533";
        case AbiProfileId::V543:        return "v543";
        case AbiProfileId::Unsupported: return "unsupported";
    }
    return "unknown";
}

} // namespace fk::abi
