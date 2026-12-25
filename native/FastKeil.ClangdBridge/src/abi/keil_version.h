#pragma once

#include <cstdint>
#include <string>
#include <string_view>

namespace fk::abi {

struct KeilHostInfo {
    std::wstring hostExePath;
    std::wstring hostExeNameLower; // e.g. L"uv4.exe"
    bool isUv4Host = false;
    bool hasFileVersion = false;
    uint16_t major = 0;
    uint16_t minor = 0;
    uint16_t build = 0;
    uint16_t revision = 0;
    std::string versionString;     // e.g. "5.43.1.0"
};

enum class AbiProfileId {
    V533,       // Verified against Keil MDK 5.33.0.0 (MSVC 14.00 /MT, TUData 0x2cc, DiagItem 0x64)
    V543,       // Verified against Keil MDK 5.43.x (MSVC 14.29 /MT, TUData 0x2cc, DiagItem 0x64)
    Unsupported // Safe no-op adapter when an unverified UV4.exe version is detected
};

// Inspect the current host process executable and its VS_FIXEDFILEINFO version.
KeilHostInfo DetectCurrentHost();

// Read file version metadata from an arbitrary executable path (also used by unit tests).
bool QueryExecutableFileVersion(const std::wstring& exePath,
                                uint16_t& outMajor,
                                uint16_t& outMinor,
                                uint16_t& outBuild,
                                uint16_t& outRevision);

// Resolve which Keil ABI profile should be used for a given host and optional config override.
// overrideName: "", "auto", "v543", "unsupported" / "noop".
AbiProfileId ResolveAbiProfile(const KeilHostInfo& host, std::string_view overrideName);

const char* AbiProfileName(AbiProfileId id);

} // namespace fk::abi
